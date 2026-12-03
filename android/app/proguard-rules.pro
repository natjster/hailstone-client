-keep class org.libsdl.app.** { *; }
-keep class org.projecthailstone.hailstone.** { *; }
-keep class org.projecthailstone.hailstone.AndroidSelfUpdater { *; }
-keep class org.projecthailstone.hailstone.AndroidUpdateReceiver { *; }
-keepclasseswithmembernames class * {
    native <methods>;
}
-keepclassmembers class org.projecthailstone.hailstone.AndroidSelfUpdater {
    public static native void nativeOnSelfUpdateInstallResult(int, java.lang.String);
}
