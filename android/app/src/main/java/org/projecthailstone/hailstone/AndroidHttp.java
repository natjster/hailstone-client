package org.projecthailstone.hailstone;

import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;

/**
 * Streaming HTTP/HTTPS GET helper backed by Android's platform HttpURLConnection
 * (system TLS 1.3 + system CA trust store, zero bundled TLS libraries).
 *
 * Driven via JNI from native worker threads (src/platform/http_get.cpp).
 */
public final class AndroidHttp {
    private static final int MAX_REDIRECTS = 10;

    private AndroidHttp() {}

    public static final class Session {
        private final Object lock = new Object();
        private volatile boolean aborted = false;
        private HttpURLConnection activeConn = null;
        private InputStream activeStream = null;

        private int status = 0;
        private String finalUrl = "";
        private long contentLength = -1L;
        private String error = "";

        public Session() {}

        public boolean open(String urlStr, String userAgent, int connectTimeoutMs, int readTimeoutMs) {
            if (urlStr == null || urlStr.isEmpty()) {
                error = "not an http or https address";
                return false;
            }
            String currentUrl = urlStr;
            boolean mustBeHttps = false;
            int hops = 0;

            while (true) {
                if (aborted) {
                    error = "cancelled";
                    return false;
                }
                HttpURLConnection conn = null;
                try {
                    URL url = new URL(currentUrl);
                    String proto = url.getProtocol();
                    boolean isHttps = "https".equalsIgnoreCase(proto);
                    boolean isHttp = "http".equalsIgnoreCase(proto);
                    if (!isHttps && !isHttp) {
                        error = "not an http or https address";
                        return false;
                    }
                    if (mustBeHttps && !isHttps) {
                        error = "refused redirect from https to http";
                        return false;
                    }
                    if (isHttps) {
                        mustBeHttps = true;
                    }

                    conn = (HttpURLConnection) url.openConnection();
                    synchronized (lock) {
                        if (aborted) {
                            error = "cancelled";
                            try {
                                conn.disconnect();
                            } catch (Throwable ignored) {}
                            return false;
                        }
                        activeConn = conn;
                    }

                    conn.setRequestMethod("GET");
                    conn.setInstanceFollowRedirects(false);
                    conn.setConnectTimeout(Math.max(1000, connectTimeoutMs));
                    conn.setReadTimeout(Math.max(1000, readTimeoutMs));
                    conn.setUseCaches(false);
                    // Request raw wire bytes so Content-Length matches received byte count (matching WinHTTP/libcurl).
                    conn.setRequestProperty("Accept-Encoding", "identity");
                    if (userAgent != null && !userAgent.isEmpty()) {
                        conn.setRequestProperty("User-Agent", userAgent);
                    }

                    int code = conn.getResponseCode();
                    if (aborted) {
                        error = "cancelled";
                        disconnectQuietly(conn);
                        return false;
                    }

                    if (code == HttpURLConnection.HTTP_MOVED_PERM
                            || code == HttpURLConnection.HTTP_MOVED_TEMP
                            || code == HttpURLConnection.HTTP_SEE_OTHER
                            || code == 307
                            || code == 308) {
                        String location = conn.getHeaderField("Location");
                        disconnectQuietly(conn);
                        if (location == null || location.isEmpty()) {
                            status = code;
                            error = "the server sent a redirect with no Location";
                            return false;
                        }
                        if (hops >= MAX_REDIRECTS) {
                            status = code;
                            error = "too many redirects";
                            return false;
                        }
                        URL next = new URL(url, location);
                        currentUrl = next.toExternalForm();
                        hops++;
                        continue;
                    }

                    status = code;
                    finalUrl = conn.getURL() != null ? conn.getURL().toExternalForm() : currentUrl;
                    if (code < 200 || code >= 300) {
                        error = "the server answered HTTP " + code;
                        disconnectQuietly(conn);
                        return false;
                    }

                    String encoding = conn.getContentEncoding();
                    if (encoding == null || encoding.isEmpty() || "identity".equalsIgnoreCase(encoding)) {
                        contentLength = conn.getContentLengthLong();
                    } else {
                        contentLength = -1L;
                    }

                    InputStream stream = conn.getInputStream();
                    synchronized (lock) {
                        if (aborted) {
                            error = "cancelled";
                            closeQuietly(stream);
                            disconnectQuietly(conn);
                            return false;
                        }
                        activeStream = stream;
                    }
                    return true;
                } catch (IOException | RuntimeException e) {
                    disconnectQuietly(conn);
                    if (aborted) {
                        error = "cancelled";
                    } else {
                        String msg = e.getMessage();
                        error = (msg != null && !msg.isEmpty())
                                ? e.getClass().getSimpleName() + ": " + msg
                                : e.getClass().getSimpleName();
                    }
                    return false;
                }
            }
        }

        /**
         * Reads up to buf.length bytes into buf.
         * Returns >0 bytes read, 0 on EOF, or -1 on error/cancellation.
         */
        public int read(byte[] buf) {
            if (aborted) {
                error = "cancelled";
                return -1;
            }
            InputStream stream;
            synchronized (lock) {
                stream = activeStream;
            }
            if (stream == null) {
                return 0;
            }
            try {
                int n = stream.read(buf, 0, buf.length);
                if (aborted) {
                    error = "cancelled";
                    return -1;
                }
                return n < 0 ? 0 : n;
            } catch (IOException | RuntimeException e) {
                if (aborted) {
                    error = "cancelled";
                } else {
                    String msg = e.getMessage();
                    error = (msg != null && !msg.isEmpty())
                            ? e.getClass().getSimpleName() + ": " + msg
                            : e.getClass().getSimpleName();
                }
                return -1;
            }
        }

        public void cancel() {
            InputStream stream;
            HttpURLConnection conn;
            synchronized (lock) {
                aborted = true;
                stream = activeStream;
                conn = activeConn;
                activeStream = null;
                activeConn = null;
            }
            closeQuietly(stream);
            if (conn != null) {
                try {
                    conn.disconnect();
                } catch (Throwable ignored) {}
            }
        }

        public void close() {
            InputStream stream;
            HttpURLConnection conn;
            synchronized (lock) {
                stream = activeStream;
                conn = activeConn;
                activeStream = null;
                activeConn = null;
            }
            closeQuietly(stream);
            if (conn != null) {
                try {
                    conn.disconnect();
                } catch (Throwable ignored) {}
            }
        }

        public int getStatus() {
            return status;
        }

        public String getFinalUrl() {
            return finalUrl != null ? finalUrl : "";
        }

        public long getContentLength() {
            return contentLength;
        }

        public String getError() {
            return error != null ? error : "";
        }

        private void disconnectQuietly(HttpURLConnection conn) {
            synchronized (lock) {
                if (activeConn == conn) {
                    activeConn = null;
                }
            }
            if (conn != null) {
                try {
                    conn.disconnect();
                } catch (Throwable ignored) {}
            }
        }

        private static void closeQuietly(InputStream stream) {
            if (stream != null) {
                try {
                    stream.close();
                } catch (Throwable ignored) {}
            }
        }
    }
}
