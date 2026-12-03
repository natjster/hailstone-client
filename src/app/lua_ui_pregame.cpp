// The client's own pre-game screens for the UI packs: the login screen (ui::LoginView), the server select
// (ui::ServerSelectView), the character select (ui::CharacterSelectView) and the character creation
// (ui::CharacterCreateView). A Hailstone extension: these screens are
// the client's, not the original's (eqmain.dll's login and server select pages and CCharacterListWnd are not
// followed), so the packs draw them in their own look over the same views and actions the ImGui screens of
// ui/dev_screens.cpp use. A pack's window that reads a view each frame stands in for the client's screen
// (UiApi::replaces); its buttons come back to the client as the screen's actions. Lists are 1-based here, 0 none.
// Only the pack's own windows (and the player's scripts in it) see these screens: a plugin's window
// (LuaUi::caller_tag) gets nil and its actions do nothing, as the login view holds the typed or saved password.
// One action is taken per frame: a second in the same frame replaces the first.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lua.hpp>

#include "app/lua_ui_windows.h"
#include "core/ascii_case.h"
#include "core/lua_keep.h"
#include "core/wipe.h"
#include "core/server_profile.h"
#include "game/eq_names.h"
#include "game/zone_names.h"
#include "net/game_connection.h"
#include "ui/dev_screens.h"
#include "ui/lua/lua_host.h"

namespace hailstone::app {

namespace {

UiHost& host_of(lua_State* L) { return *static_cast<UiHost*>(lua_touserdata(L, lua_upvalueindex(1))); }

// The pre-game screens are the pack's; a plugin's window has no part in them.
bool plugin_window() { return !ui::lua::LuaUi::caller_tag().empty(); }

// The window drawing this screen keeps it from the client.
void mark(lua_State* L, std::string_view screen) {
    auto* s = static_cast<ScreenReplacements*>(lua_touserdata(L, lua_upvalueindex(2)));
    if (s && s->at && s->frame) (*s->at)[std::string(screen)] = *s->frame;
}

void set_int(lua_State* L, const char* key, lua_Integer value) {
    lua_pushinteger(L, value);
    lua_setfield(L, -2, key);
}

// The login, server select and character select views are written through one of these. LuaOut builds the Lua
// table; Fingerprint hashes the same calls (every key, value and table edge), so a view's revision (push_view)
// changes whenever the table it would build changes, with no list of fields to keep in step.
struct LuaOut {
    lua_State* L;
    void table() { lua_newtable(L); }
    void close(const char* key) { lua_setfield(L, -2, key); }                          // the table as parent[key]
    void close(std::size_t i) { lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1)); } // as parent[i + 1]
    void str(const char* key, std::string_view v) {
        lua_pushlstring(L, v.data(), v.size());
        lua_setfield(L, -2, key);
    }
    void integer(const char* key, lua_Integer v) {
        lua_pushinteger(L, v);
        lua_setfield(L, -2, key);
    }
    void boolean(const char* key, bool v) {
        lua_pushboolean(L, v);
        lua_setfield(L, -2, key);
    }
    void number(const char* key, double v) {
        lua_pushnumber(L, static_cast<lua_Number>(v));
        lua_setfield(L, -2, key);
    }
    void item(std::size_t i, std::string_view v) {
        lua_pushlstring(L, v.data(), v.size());
        lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
    }
    void item(std::size_t i, lua_Integer v) {
        lua_pushinteger(L, v);
        lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
    }
};

// FNV-1a, 64 bits; only ever compared within one run.
struct Fingerprint {
    std::uint64_t h = 14695981039346656037ull;
    void byte(unsigned char b) { h = (h ^ b) * 1099511628211ull; }
    void u64(std::uint64_t v) {
        for (int k = 0; k < 8; ++k) byte(static_cast<unsigned char>(v >> (8 * k)));
    }
    void text(std::string_view s) {
        u64(s.size());
        for (char c : s) byte(static_cast<unsigned char>(c));
    }
    void key(char tag, const char* k) {
        byte(static_cast<unsigned char>(tag));
        text(k);
    }
    void table() { byte('{'); }
    void close(const char* k) { key('}', k); }
    void close(std::size_t i) {
        byte(']');
        u64(i);
    }
    void str(const char* k, std::string_view v) {
        key('s', k);
        text(v);
    }
    void integer(const char* k, lua_Integer v) {
        key('i', k);
        u64(static_cast<std::uint64_t>(v));
    }
    void boolean(const char* k, bool v) { key(v ? 'T' : 'F', k); }
    void number(const char* k, double v) {
        key('n', k);
        u64(std::bit_cast<std::uint64_t>(v));
    }
    void item(std::size_t i, std::string_view v) {
        byte('S');
        u64(i);
        text(v);
    }
    void item(std::size_t i, lua_Integer v) {
        byte('I');
        u64(i);
        u64(static_cast<std::uint64_t>(v));
    }
};

// The same calls kept in C++ first (inside cxx_guard, in a box the state owns) and only then made on the Lua state
// (replay): the views are built from strings and lists made for them (a character's names, the quick list), which
// would be alive in the emitting frame across a push that can raise, and a raise skips their destructors (Lua is built
// as C: core/lua_keep.h). The keys are the emitters' literals, kept as pointers.
struct Recorder {
    enum class Kind : unsigned char { Table, CloseKey, CloseIndex, Str, Integer, Boolean, Number, ItemStr, ItemInt };
    struct Op {
        Kind kind = Kind::Table;
        const char* key = nullptr;
        std::size_t index = 0;
        lua_Integer n = 0;
        double d = 0;
        std::string text;
    };
    std::vector<Op> ops;
    Op& add(Kind kind, const char* key = nullptr) {
        Op& op = ops.emplace_back();
        op.kind = kind;
        op.key = key;
        return op;
    }
    void table() { add(Kind::Table); }
    void close(const char* key) { add(Kind::CloseKey, key); }
    void close(std::size_t i) { add(Kind::CloseIndex).index = i; }
    void str(const char* key, std::string_view v) { add(Kind::Str, key).text = v; }
    void integer(const char* key, lua_Integer v) { add(Kind::Integer, key).n = v; }
    void boolean(const char* key, bool v) { add(Kind::Boolean, key).n = v ? 1 : 0; }
    void number(const char* key, double v) { add(Kind::Number, key).d = v; }
    void item(std::size_t i, std::string_view v) {
        Op& op = add(Kind::ItemStr);
        op.index = i;
        op.text = v;
    }
    void item(std::size_t i, lua_Integer v) {
        Op& op = add(Kind::ItemInt);
        op.index = i;
        op.n = v;
    }
    // Makes the recorded calls on the table on top of the stack.
    void replay(lua_State* L) const {
        LuaOut out{L};
        for (const Op& op : ops) {
            switch (op.kind) {
            case Kind::Table: out.table(); break;
            case Kind::CloseKey: out.close(op.key); break;
            case Kind::CloseIndex: out.close(op.index); break;
            case Kind::Str: out.str(op.key, op.text); break;
            case Kind::Integer: out.integer(op.key, op.n); break;
            case Kind::Boolean: out.boolean(op.key, op.n != 0); break;
            case Kind::Number: out.number(op.key, op.d); break;
            case Kind::ItemStr: out.item(op.index, op.text); break;
            case Kind::ItemInt: out.item(op.index, op.n); break;
            }
        }
    }
};

// A table made by emit (a view's calls), through a Recorder; with `revision`, view.revision set to it.
template <class Emit>
int push_recorded(lua_State* L, const Emit& emit, std::optional<lua_Integer> revision = std::nullopt) {
    core::LuaScratch<Recorder> rec(L); // (called every frame: one box kept for the state)
    const int box = rec.kept() ? 0 : lua_gettop(L); // (a nested call's box is on the stack)
    core::cxx_guard(L, [&] { emit(*rec); });
    lua_newtable(L);
    rec->replay(L);
    if (revision) set_int(L, "revision", *revision);
    rec->ops = {};
    rec.release();
    if (box) lua_remove(L, box);
    return 1;
}

template <class Out>
void emit_status(Out& o, const ui::StatusLine& status) {
    o.table();
    o.str("text", status.text);
    o.boolean("error", status.is_error);
    o.str("kind", status.is_error ? status.kind : std::string());
    o.close("status");
}

// A view's table, with its revision (view.revision). Given the revision of the table the script holds (argument
// arg) and nothing changed since, true instead: the script keeps its table, and nothing is built.
template <class Emit>
int push_view(lua_State* L, int arg, const Emit& emit) {
    int known = 0;
    const lua_Integer held = lua_tointegerx(L, arg, &known);
    std::uint64_t h = 0;
    core::cxx_guard(L, [&] {
        Fingerprint f;
        emit(f);
        h = f.h;
    });
    const auto revision = static_cast<lua_Integer>(h);
    if (known && held == revision) {
        lua_pushboolean(L, 1);
        return 1;
    }
    return push_recorded(L, emit, revision);
}

// A 1-based Lua index as a 0-based one; -1 when out of [1, n].
int index_arg(lua_State* L, int arg, std::size_t n) {
    lua_Integer i = luaL_optinteger(L, arg, 0);
    return i >= 1 && i <= static_cast<lua_Integer>(n) ? static_cast<int>(i - 1) : -1;
}

// ---------------------------------------------------------------- login

bool login_ready(const ui::LoginView& v) {
    return !v.busy && !v.username.empty() && !v.password.empty() && !v.host.empty();
}

template <class Out>
void emit_strings(Out& o, const char* key, const std::vector<std::string>& list) {
    o.table();
    for (std::size_t i = 0; i < list.size(); ++i) o.item(i, list[i]);
    o.close(key);
}

// view.addons (docs/addons.md): the add-on manager's part of the login screen.
template <class Out>
void emit_addons(Out& o, const ui::AddonsView& a) {
    o.table();
    o.boolean("open", a.open);
    o.boolean("available", a.available);
    o.str("whyOff", a.why_off);
    o.str("link", a.link);
    o.boolean("inspecting", a.inspecting);
    o.boolean("moving", a.moving);
    emit_status(o, a.status);
    o.str("server", a.server);
    o.table();
    for (std::size_t i = 0; i < a.suggestions.size(); ++i) {
        const ui::AddonSuggestionView& sg = a.suggestions[i];
        o.table();
        o.str("name", sg.name);
        o.str("source", sg.source);
        o.str("text", sg.text);
        o.boolean("fromServer", sg.from_server);
        o.boolean("required", sg.required);
        o.close(i);
    }
    o.close("suggestions");
    if (a.offer) {
        const ui::AddonOfferView& of = *a.offer;
        o.table();
        o.str("name", of.name);
        o.str("kind", of.kind);
        o.str("version", of.version);
        o.str("author", of.author);
        o.str("description", of.description);
        o.str("source", of.source);
        o.str("page", of.page);
        o.str("notes", of.notes);
        o.str("key", of.key);
        o.str("installedVersion", of.installed_version);
        o.boolean("older", of.older);
        o.boolean("autoload", of.autoload);
        o.str("blocked", of.blocked);
        emit_strings(o, "caps", of.caps);
        emit_strings(o, "needs", of.needs);
        o.str("neededBy", of.needed_by);
        o.close("offer");
    }
    o.table();
    for (std::size_t i = 0; i < a.rows.size(); ++i) {
        const ui::AddonRowView& r = a.rows[i];
        o.table();
        o.str("name", r.name);
        o.str("kind", r.kind);
        o.str("group", r.group);
        o.str("version", r.version);
        o.str("source", r.source);
        o.str("page", r.page);
        o.str("author", r.author);
        o.str("description", r.description);
        o.str("state", r.state);
        o.str("stateText", r.state_text);
        o.str("newVersion", r.new_version);
        emit_strings(o, "caps", r.caps);
        emit_strings(o, "newCaps", r.new_caps);
        emit_strings(o, "modified", r.modified);
        o.str("note", r.note);
        o.str("consent", r.consent);
        o.boolean("autoUpdate", r.auto_update);
        o.boolean("managed", r.managed);
        o.boolean("enabled", r.enabled);
        o.boolean("signed", r.signed_);
        o.boolean("canUpdate", r.can_update);
        o.boolean("canRemove", r.can_remove);
        o.boolean("canStart", r.can_start);
        o.str("folder", r.folder);
        o.close(i);
    }
    o.close("rows");
    // The store (docs/addons.md "Finding add-ons")
    o.boolean("browsing", a.browsing);
    o.boolean("browsed", a.browsed);
    o.str("storeError", a.store_error);
    o.table();
    for (std::size_t i = 0; i < a.store.size(); ++i) {
        const ui::AddonStoreItemView& it = a.store[i];
        o.table();
        o.str("name", it.name);
        o.str("source", it.source);
        o.str("page", it.page);
        o.str("kind", it.kind);
        o.str("version", it.version);
        o.str("author", it.author);
        o.str("description", it.description);
        o.str("worlds", it.worlds);
        o.str("installedVersion", it.installed_version);
        o.str("state", it.state);
        o.str("problem", it.problem);
        o.close(i);
    }
    o.close("store");
    o.close("addons");
}

const ui::AddonRowView* addon_row(const ui::AddonsView& a, std::string_view name) {
    const ui::AddonRowView* found = nullptr;
    for (const auto& r : a.rows)
        if (r.name == name && (!found || r.group == "installed")) found = &r;
    return found;
}

template <class Out>
void emit_saved_character(Out& o, const SavedCharacter& c) {
    o.table();
    o.str("name", c.name);
    o.str("world", c.world);
    o.integer("level", c.level);
    o.str("classes", c.classes);
}

// The picked server's box sets (core/box_sets.h) and the box set screen's state.
template <class Out>
void emit_box_sets(Out& o, const ui::LoginView& v) {
    const ui::BoxSetsView& b = v.box;
    const bool keyring = ui::can_save_passwords(v);
    o.table();
    for (std::size_t i = 0; i < b.sets.sets.size(); ++i) {
        const BoxSet& s = b.sets.sets[i];
        o.table();
        o.str("name", s.name);
        o.str("pacing", s.pacing == BoxPacing::Delay ? "delay" : "ready");
        o.integer("delay", s.delay);
        o.integer("maxLoading", s.max_loading);
        o.boolean("launcher", s.launcher);
        o.boolean("arrange", s.arrange);
        o.integer("backgroundFps", s.background_fps);
        o.boolean("relaunch", s.relaunch);
        o.table();
        for (std::size_t j = 0; j < s.entries.size(); ++j) {
            const BoxEntry& e = s.entries[j];
            const SavedAccount* a = nullptr;
            for (const auto& sa : v.accounts)
                if (iequals(sa.username, e.username)) a = &sa;
            o.table();
            o.str("username", e.username);
            o.str("world", e.world);
            o.str("character", e.character);
            o.str("tag", e.tag);
            o.boolean("on", e.on);
            o.boolean("minimized", e.minimized);
            o.boolean("saved", a != nullptr);
            o.boolean("passwordSaved", a && a->save_password && keyring);
            o.boolean("online", ui::box_online(v, e.username));
            o.close(j);
        }
        o.close("entries");
        o.close(i);
    }
    o.close("boxSets");
    const BoxSet* set = ui::selected_box_set(v);
    o.integer("boxSet", set ? b.selected + 1 : 0);
    lua_Integer on = 0;
    if (set)
        for (const auto& e : set->entries) on += e.on ? 1 : 0;
    o.integer("boxCount", on);
    o.boolean("boxReady", ui::box_ready(v));
    o.boolean("boxLaunching", v.box_launching);
    emit_strings(o, "boxMissing", ui::box_missing_passwords(v));
    o.table();
    o.str("text", b.status.text);
    o.boolean("error", b.status.is_error);
    o.close("boxStatus");
    o.str("boxCopyBackup", b.copy_backup);
    o.str("boxExport", set ? export_box_set(*set) : std::string());
}

template <class Out>
void emit_login(Out& o, const ui::LoginView& v) {
    o.boolean("busy", v.busy);
    emit_status(o, v.status);
    // The updater's news (docs/updater.md); nil when it has none. text is the sentence every screen shows.
    if (std::string text = ui::update_notice_text(v.update); !text.empty()) {
        const ui::UpdateNotice& u = v.update;
        o.table();
        o.str("text", text);
        o.str("state", u.state);
        o.str("version", u.version);
        o.str("current", u.current);
        o.str("notes", u.notes);
        o.str("error", u.error);
        o.boolean("canDownload", (u.state == "available" && u.has_package) || u.state == "failed");
        o.boolean("canRestart", u.state == "ready" && u.can_restart);
        o.boolean("isAndroid", u.is_android);
        o.str("restartLabel", u.is_android ? "Install update" : "Restart now");
        o.boolean("canSkip", u.state == "available");
        o.boolean("hasNotes", !u.notes.empty() && !u.state.empty());
        o.number("progress", static_cast<double>(u.progress));
        o.close("update");
    }
    // This build and the updater's word on it, for the screen's corner (docs/updater.md "What the player sees"):
    // always there, unlike update.
    o.table();
    o.str("version", v.update.current);
    o.str("build", v.version);
    o.str("status", v.update.check);
    o.str("text", ui::update_status_text(v.update));
    o.str("page", v.project_page);
    emit_strings(o, "notes", v.release_notes);
    o.close("about");
    emit_addons(o, v.addons);
    {
        const ui::TriunePatcherView& tp = v.triune_patcher;
        o.table();
        o.boolean("enabled", tp.enabled);
        o.str("channel", tp.channel);
        o.str("mode", tp.mode);
        o.str("phase", tp.phase);
        o.boolean("running", tp.running);
        o.boolean("ok", tp.ok);
        o.str("gameDir", tp.game_dir);
        o.str("manifestVersion", tp.manifest_version);
        o.str("currentFile", tp.current_file);
        o.str("summary", tp.summary);
        o.str("error", tp.error);
        o.number("filesTotal", static_cast<double>(tp.files_total));
        o.number("filesDone", static_cast<double>(tp.files_done));
        o.number("filesVerified", static_cast<double>(tp.files_verified));
        o.number("filesNeedUpdate", static_cast<double>(tp.files_need_update));
        o.number("filesUpdated", static_cast<double>(tp.files_updated));
        o.number("filesDeleted", static_cast<double>(tp.files_deleted));
        o.number("filesSkippedWindows", static_cast<double>(tp.files_skipped_windows));
        o.number("errors", static_cast<double>(tp.errors));
        o.number("bytesTotal", static_cast<double>(tp.bytes_total));
        o.number("bytesDone", static_cast<double>(tp.bytes_done));
        o.close("triunePatcher");
    }
    o.boolean("transient", v.transient);
    o.str("version", v.version); // this build (LoginView::version), "" none
    o.boolean("ready", login_ready(v));
    o.boolean("sessionTicketAvailable", v.session_ticket_available);
    o.table();
    for (std::size_t i = 0; i < v.profiles.size(); ++i) {
        const ServerProfile& p = v.profiles[i];
        o.table();
        o.str("id", p.id);
        o.str("name", p.name);
        o.str("host", p.host);
        o.integer("port", p.port);
        o.str("ui", p.ui.empty() ? v.default_ui : p.ui);
        o.close(i);
    }
    o.close("servers");
    o.integer("selected", v.selected >= 0 && v.selected < static_cast<int>(v.profiles.size()) ? v.selected + 1 : 0);
    o.str("name", v.name);
    o.str("host", v.host);
    o.integer("port", v.port);
    o.str("username", v.username);
    o.str("password", v.password);
    o.boolean("remember", v.remember);
    const bool keyring = ui::can_save_passwords(v);
    o.boolean("savePassword", v.save_password && v.remember && keyring);
    o.boolean("canSavePasswords", keyring);
    o.boolean("music", v.pregame_music);
    o.str("ui", v.ui);
    o.str("defaultUi", v.default_ui);
    o.table();
    for (std::size_t i = 0; i < v.ui_packs.size(); ++i) {
        const ui::UiPack& p = v.ui_packs[i];
        o.table();
        o.str("id", p.id);
        o.str("name", p.name);
        o.str("description", p.description);
        o.str("input", p.input);
        o.boolean("available", p.available);
        o.str("reason", p.unavailable_reason);
        o.close(i);
    }
    o.close("uiPacks");
    o.table();
    for (std::size_t i = 0; i < v.accounts.size(); ++i) {
        const SavedAccount& a = v.accounts[i];
        o.table();
        o.str("username", a.username);
        o.boolean("passwordSaved", a.save_password);
        o.boolean("canBox", a.save_password && keyring);
        o.str("world", a.world);
        o.str("character", a.character);
        o.table();
        for (std::size_t j = 0; j < a.characters.size(); ++j) {
            emit_saved_character(o, a.characters[j]);
            o.close(j);
        }
        o.close("characters");
        o.close(i);
    }
    o.close("accounts");
    emit_strings(o, "worlds", v.worlds);
    const auto quick = ui::quick_characters(v);
    o.table();
    for (std::size_t i = 0; i < quick.size(); ++i) {
        const ui::QuickCharacter& q = quick[i];
        emit_saved_character(o, q.character);
        o.str("account", q.username);
        o.boolean("passwordSaved", q.password_saved);
        o.boolean("last", q.last);
        o.close(i);
    }
    o.close("characters");
    o.integer("quick", v.quick_selected >= 0 && v.quick_selected < static_cast<int>(quick.size()) ? v.quick_selected + 1 : 0);
    o.table();
    for (std::size_t i = 0; i < v.game_folders.size(); ++i) {
        const ui::GameFolder& f = v.game_folders[i];
        o.table();
        o.str("path", f.path);
        o.str("label", ui::game_folder_label(f));
        o.boolean("live", f.live);
        o.boolean("usable", f.usable);
        o.close(i);
    }
    o.close("gameFolders");
    o.boolean("gameFolderFixed", v.game_folder_fixed);
    o.str("assetsDir", ui::selected_assets_dir(v).string());
    emit_box_sets(o, v);
    o.boolean("firstStart", v.first_start && !v.transient);
}

// view = hs.LoginScreen([revision])   -- nil unless the client shows its login screen; reading it draws the screen
// in the client's place this frame. view.revision changes whenever anything in the view does: given the revision of
// the table the script holds, hs.LoginScreen gives true while nothing changed (keep that table; nothing is built),
// else a new view. (The same holds for hs.ServerSelect and hs.CharacterSelect.)
// view: revision, busy, status {text, error, kind (an error's: "connect", "account" or ""; net::login_error_kind)},
//   transient (a test login: no saved servers), ready (Login can go),
//   sessionTicketAvailable (the app holds a returned ticket for this endpoint; no ticket value is exposed),
//   servers {name, host, port, id, ui}, selected (0: a new server), name, host, port, username, password, remember,
//   savePassword, canSavePasswords, music, ui, defaultUi, uiPacks {id, name, description, input, available, reason},
//   accounts {username, passwordSaved, box, canBox, world, character, characters {name, world, level, classes}},
//   worlds, characters {name, world, level, classes, account, passwordSaved, last}, quick (0: none),
//   gameFolders {path, label, live, usable} (the one in use first), gameFolderFixed, assetsDir, boxCount, boxReady,
//   firstStart (the first-start setup: no login has gone through yet, and no saved server keeps an account),
//   addons (docs/addons.md): open (the panel shown: hs.LoginSet "addonsOpen"), available (links can be installed;
//     else whyOff says why), link, inspecting, moving (files being installed or removed: Remove and the switches
//     wait), status,
//     server (the picked server's name), suggestions {name ("" a server's suggestion), source, text, fromServer,
//       required} (the picked server's offered add-ons: docs/addons.md "Suggested add-ons"),
//     offer {name, kind, version, author, description, source, page, notes, key
//     (the signing key's start, "" unsigned), installedVersion, blocked (why not, "" it can), caps (in words),
//     needs (its requires and wants, a sentence each), neededBy (the add-on just installed that names it, "" none)},
//     rows {name, kind ("script"/"plugin"/"tool"/"upscaler"), group ("installed", "manual", "server"), version, source, page, author,
//     description, state, stateText, newVersion, caps, newCaps, modified, note, autoUpdate, signed, canUpdate,
//     canRemove, canStart (an installed tool: hs.LoginDo "addonStart"), folder, consent (the server's compiled plugins: "allowed", "denied", "unasked"; else "")}.
int LoginScreen(lua_State* L) {
    UiHost& h = host_of(L);
    // An interface Hailstone does not ship never sees the login screen (UiHost::trusted_ui): the password and the
    // add-on manager's installs, removals and approvals are the built-in pack's, which draws this screen under it
    // (ClientApp::use_ui_pack).
    if (!h.login || plugin_window() || !h.trusted_ui) {
        lua_pushnil(L);
        return 1;
    }
    mark(L, "LoginScreen");
    const ui::LoginView& v = *h.login;
    return push_view(L, 1, [&v](auto& o) { emit_login(o, v); });
}

// Hailstone: "host:port" typed or pasted in the address puts the port in its own field (as a server's website often
// writes it). Only one colon with 1 to 5 digits after it, 1..65535, is split off; anything else (an IPv6 address, a
// colon with no number yet) stays as typed.
void split_host_port(std::string& host, int& port) {
    const auto colon = host.find(':');
    if (colon == std::string::npos || host.find(':', colon + 1) != std::string::npos) return;
    const std::string_view digits = std::string_view(host).substr(colon + 1);
    if (digits.empty() || digits.size() > 5) return;
    int n = 0;
    for (char c : digits) {
        if (c < '0' || c > '9') return;
        n = n * 10 + (c - '0');
    }
    if (n < 1 || n > 65535) return;
    port = n;
    host.resize(colon);
}

// hs.LoginSet(field, value): a field as the player edits it. "name", "host" (a "host:port" also sets the port),
// "username", "password", "ui" (a pack's id: the client switches to it at once, and a saved server keeps it at once),
// strings; "port", 1..65535; "remember", "savePassword", "music" (the pre-game music, kept in hailstone.ini at once),
// booleans; "quick", the Characters list's row (0: none); "addonLink", the add-on link field; "addonsOpen", the
// add-ons panel shown.
int LoginSet(lua_State* L) {
    UiHost& h = host_of(L);
    if (!h.login || h.login->busy || plugin_window() || !h.trusted_ui) return 0; // (LoginScreen)
    ui::LoginView& v = *h.login;
    const std::string_view field = luaL_checkstring(L, 1);
    auto text = [&] { return std::string(luaL_checkstring(L, 2)); };
    if (field == "name") v.name = text();
    else if (field == "host") {
        std::string s = text();
        std::erase_if(s, [](char c) { return c == ' ' || c == '\t'; }); // CharsNoBlank, as the client's field
        split_host_port(s, v.port);
        v.host = std::move(s);
    } else if (field == "port") v.port = static_cast<int>(std::clamp<lua_Integer>(luaL_checkinteger(L, 2), 1, 65535));
    else if (field == "username") v.username = text();
    else if (field == "password") v.password = text();
    else if (field == "remember") v.remember = lua_toboolean(L, 2) != 0;
    else if (field == "savePassword") {
        if (v.remember && ui::can_save_passwords(v)) v.save_password = lua_toboolean(L, 2) != 0;
    } else if (field == "music") {
        v.pregame_music = lua_toboolean(L, 2) != 0;
        h.login_action = static_cast<int>(ui::LoginAction::MusicChanged);
    } else if (field == "ui") {
        std::string id = text();
        if (std::none_of(v.ui_packs.begin(), v.ui_packs.end(), [&](const ui::UiPack& p) { return p.id == id; }))
            return 0;
        v.ui = id;
        // A saved server keeps it at once (its server.ini; only the interface: the other fields wait for Save or
        // Log in), so picking another server or quitting does not lose it, as the in-game Options' choice.
        const std::string profile = ui::selected_profile_id(v);
        if (!v.transient && !profile.empty()) {
            if (auto saved = load_profile(profile, v.servers_dir); saved && saved->ui != id) {
                saved->ui = id;
                if (save_profile(*saved, v.servers_dir))
                    v.profiles[static_cast<std::size_t>(v.selected)].ui = id;
            }
        }
    } else if (field == "addonLink") {
        v.addons.link = text().substr(0, 400);
    } else if (field == "addonsOpen") {
        v.addons.open = lua_toboolean(L, 2) != 0;
    } else if (field == "quick") {
        const std::size_t n = ui::quick_characters(v).size(); // (gone before the argument is checked)
        v.quick_selected = index_arg(L, 2, n);
    } else {
        return luaL_error(L, "hs.LoginSet: no field %s", lua_tostring(L, 1));
    }
    return 0;
}

SavedAccount* account_named(ui::LoginView& v, std::string_view username) {
    for (auto& a : v.accounts)
        if (a.username == username) return &a;
    return nullptr;
}

// The 0-based indices in the Lua list at `arg` (1-based there) that are within [0, n).
std::vector<int> index_list(lua_State* L, int arg, std::size_t n) {
    std::vector<int> out;
    if (!lua_istable(L, arg)) return out;
    const lua_Integer len = static_cast<lua_Integer>(lua_rawlen(L, arg));
    for (lua_Integer k = 1; k <= len && out.size() < kBoxMaxEntries; ++k) {
        lua_rawgeti(L, arg, k);
        int is = 0;
        const lua_Integer i = lua_tointegerx(L, -1, &is);
        lua_pop(L, 1);
        if (is && i >= 1 && i <= static_cast<lua_Integer>(n) &&
            std::find(out.begin(), out.end(), static_cast<int>(i - 1)) == out.end())
            out.push_back(static_cast<int>(i - 1));
    }
    return out;
}

// One field of a box set's entry, from hs.LoginDo "boxEntrySet" / "boxEntriesSet". The character carries its world
// (the account's characters as the login screen saw them); "" stops at character select.
bool set_box_entry(lua_State* L, ui::LoginView& v, BoxEntry& e, std::string_view key, int arg) {
    if (key == "on") e.on = lua_toboolean(L, arg) != 0;
    else if (key == "minimized") e.minimized = lua_toboolean(L, arg) != 0;
    else if (key == "tag") e.tag = clean_box_tag(luaL_optstring(L, arg, ""));
    else if (key == "world") {
        e.world = luaL_optstring(L, arg, "");
        e.character.clear();
    } else if (key == "character") {
        const std::string c = luaL_optstring(L, arg, "");
        e.character.clear();
        if (c.empty()) return true;
        const SavedAccount* a = account_named(v, e.username);
        const SavedCharacter* pick = nullptr;
        if (a)
            for (const auto& sc : a->characters)
                if (sc.name == c && (!pick || sc.world == e.world)) pick = &sc;
        if (!pick) return false;
        e.character = pick->name;
        e.world = pick->world;
    } else {
        return false;
    }
    return true;
}

// The box set screen's actions (hs.LoginDo "box..."): false when it cannot go. Each edit of the sets returns
// BoxSetsChanged (saved at once).
bool box_do(lua_State* L, ui::LoginView& v, std::string_view what, std::optional<ui::LoginAction>& action) {
    using A = ui::LoginAction;
    ui::BoxSetsView& b = v.box;
    auto& sets = b.sets.sets;
    BoxSet* set = ui::selected_box_set(v);
    const auto entry_at = [&](int arg) -> BoxEntry* {
        if (!set) return nullptr;
        const int i = index_arg(L, arg, set->entries.size());
        return i < 0 ? nullptr : &set->entries[static_cast<std::size_t>(i)];
    };
    bool changed = true;
    if (what == "boxSetPick") {
        const int i = index_arg(L, 2, sets.size());
        if (i < 0) return false;
        b.selected = i;
        b.copy_to.clear();
    } else if (what == "boxSetNew" || what == "boxSetDuplicate") {
        if (sets.size() >= 64) return false;
        BoxSet fresh;
        if (what == "boxSetDuplicate") {
            if (!set) return false;
            fresh = *set;
        }
        fresh.name = unique_box_set_name(b.sets, luaL_optstring(L, 2, what == "boxSetNew" ? "New set" : fresh.name.c_str()));
        sets.push_back(std::move(fresh));
        b.selected = static_cast<int>(sets.size()) - 1;
    } else if (what == "boxSetRename") {
        if (!set) return false;
        const std::string name = clean_box_set_name(luaL_checkstring(L, 2));
        if (name.empty()) return false;
        if (!iequals(name, set->name)) {
            if (find_box_set(b.sets, name)) return false;
            set->name = name;
        } else {
            set->name = name; // (a change of case)
        }
    } else if (what == "boxSetDelete") {
        if (!set) return false;
        sets.erase(sets.begin() + b.selected);
        b.selected = sets.empty() ? -1 : std::min(b.selected, static_cast<int>(sets.size()) - 1);
    } else if (what == "boxSetOption") {
        if (!set) return false;
        const std::string_view key = luaL_checkstring(L, 2);
        if (key == "pacing") set->pacing = std::string_view(luaL_checkstring(L, 3)) == "delay" ? BoxPacing::Delay
                                                                                               : BoxPacing::Ready;
        else if (key == "delay") set->delay = std::clamp(static_cast<int>(luaL_checkinteger(L, 3)), 0, kBoxMaxDelay);
        else if (key == "maxLoading")
            set->max_loading = std::clamp(static_cast<int>(luaL_checkinteger(L, 3)), 1, kBoxMaxLoading);
        else if (key == "launcher") set->launcher = lua_toboolean(L, 3) != 0;
        else if (key == "arrange") set->arrange = lua_toboolean(L, 3) != 0;
        else if (key == "relaunch") set->relaunch = lua_toboolean(L, 3) != 0;
        else if (key == "backgroundFps")
            set->background_fps = std::clamp(static_cast<int>(luaL_checkinteger(L, 3)), -1, 1000);
        else return false;
    } else if (what == "boxEntryAdd") {
        // a saved account, playing what it played last
        if (!set || set->entries.size() >= kBoxMaxEntries) return false;
        const SavedAccount* a = account_named(v, luaL_checkstring(L, 2));
        if (!a) return false;
        for (const auto& e : set->entries)
            if (iequals(e.username, a->username)) return false;
        set->entries.push_back({a->username, a->world, a->character, {}, true, false});
        if (!lua_isnoneornil(L, 3)) set_box_entry(L, v, set->entries.back(), "character", 3);
    } else if (what == "boxEntryRemove") {
        BoxEntry* e = entry_at(2);
        if (!e) return false;
        set->entries.erase(set->entries.begin() + (e - set->entries.data()));
        b.copy_to.clear();
    } else if (what == "boxEntryMove") {
        BoxEntry* e = entry_at(2);
        const int to = set ? index_arg(L, 3, set->entries.size()) : -1;
        if (!e || to < 0) return false;
        const auto from = static_cast<std::size_t>(e - set->entries.data());
        BoxEntry moved = std::move(set->entries[from]);
        set->entries.erase(set->entries.begin() + static_cast<std::ptrdiff_t>(from));
        set->entries.insert(set->entries.begin() + to, std::move(moved));
        b.copy_to.clear();
    } else if (what == "boxEntrySet") {
        BoxEntry* e = entry_at(2);
        if (!e || !set_box_entry(L, v, *e, luaL_checkstring(L, 3), 4)) return false;
    } else if (what == "boxEntriesSet") {
        // several at once: on, minimized, tag, or "remove"
        if (!set) return false;
        auto list = index_list(L, 2, set->entries.size());
        const std::string_view key = luaL_checkstring(L, 3);
        if (list.empty()) return false;
        if (key == "remove") {
            std::sort(list.rbegin(), list.rend());
            for (const int i : list) set->entries.erase(set->entries.begin() + i);
            b.copy_to.clear();
        } else if (key == "on" || key == "minimized" || key == "tag") {
            for (const int i : list) set_box_entry(L, v, set->entries[static_cast<std::size_t>(i)], key, 4);
        } else {
            return false;
        }
    } else if (what == "boxImport") {
        auto got = import_box_sets(luaL_checkstring(L, 2), b.sets);
        if (got.empty() || sets.size() + got.size() > 64) return false;
        b.selected = static_cast<int>(sets.size());
        for (auto& s : got) sets.push_back(std::move(s));
        b.status = {std::to_string(got.size()) + (got.size() == 1 ? " set imported." : " sets imported."), false};
    } else {
        changed = false;
        if (what == "boxPlay") {
            if (!ui::box_ready(v)) return false;
            action = A::BoxPlay;
        } else if (what == "boxCopy") {
            if (!set || v.box_launching) return false;
            const int from = index_arg(L, 2, set->entries.size());
            auto to = index_list(L, 3, set->entries.size());
            const auto parts = static_cast<unsigned>(luaL_optinteger(L, 4, 0)) & 63u;
            if (from < 0 || to.empty() || parts == 0) return false;
            b.copy_from = from;
            b.copy_to = std::move(to);
            b.copy_parts = parts;
            action = A::BoxCopy;
        } else if (what == "boxCopyUndo") {
            if (b.copy_backup.empty()) return false;
            action = A::BoxCopyUndo;
        } else if (what == "boxPasswords") {
            if (!ui::can_save_passwords(v)) return false;
            std::string pw = luaL_checkstring(L, 2);
            std::vector<std::string> names;
            if (lua_istable(L, 3)) {
                const lua_Integer len = static_cast<lua_Integer>(lua_rawlen(L, 3));
                for (lua_Integer k = 1; k <= len && names.size() < kBoxMaxEntries; ++k) {
                    lua_rawgeti(L, 3, k);
                    if (const char* s = lua_tostring(L, -1); s && account_named(v, s)) names.emplace_back(s);
                    lua_pop(L, 1);
                }
            }
            if (pw.empty() || names.empty()) {
                core::wipe(pw);
                return false;
            }
            b.password = std::move(pw);
            b.password_for = std::move(names);
            action = A::BoxPasswords;
        } else {
            return luaL_error(L, "hs.LoginDo: no action %s", lua_tostring(L, 1)) != 0;
        }
    }
    if (changed) action = A::BoxSetsChanged;
    return true;
}

// ok = hs.LoginDo(action [, arg [, value]]): what the login screen's buttons do.
//   "login"            log in with the fields (only when ready)
//   "resume_token"     use the app's returned session ticket (sessionTicketAvailable, not busy)
//   "quit"             quit the client
//   "updateDownload"   download the release the view's update offers (or try a failed download again)
//   "updateRestart"    install the downloaded release and start it (update.canRestart)
//   "updateSkip"       do not offer this release again
//   "updateNotes"      open the release's page in the system browser
//   "openProject"      open Hailstone's page (about.page) in the system browser
//   "select", i        pick saved server i (0: a new server)
//   "new"              a new server with the default fields
//   "save"             save the picked server's fields
//   "delete"           delete the picked server (ask first: its folder goes to servers/.deleted/)
//   "account", name    put a saved account in the fields (its saved password too)
//   "play" [, i]       play the Characters list's row i (else the picked one): its account, world and character
//   "gameFolder", i    play with game folder i of gameFolders; "browse": the folder picker
//   "openAssets"       open the picked server's own files folder
//   "forget", name     forget a saved account and its saved password (ask first)
//   "world", name, w   the world the account plays by --account ("" the last played)
//   the box set screen (core/box_sets.h; every edit is saved at once):
//   "boxSetPick", i    pick set i of boxSets; "boxSetNew" [, name], "boxSetDuplicate" [, name], "boxSetRename",
//                      name, "boxSetDelete" (ask first)
//   "boxSetOption", key, value  the picked set's pacing ("delay" or "ready"), delay (seconds), maxLoading,
//                      launcher, arrange, backgroundFps (0 the windows' own, -1 draw nothing), relaunch
//   "boxEntryAdd", account [, character]  add a saved account (playing what it played last, or that character);
//                      "boxEntryRemove", i; "boxEntryMove", i, to
//   "boxEntrySet", i, key, value  entry i's on, minimized, tag, world, or character ("" stop at character select)
//   "boxEntriesSet", {i...}, key, value  several entries' on, minimized or tag; key "remove" takes them out
//   "boxImport", text  add the sets in pasted text (an export: boxExport)
//   "boxPlay"          play the picked set (boxReady)
//   "boxCopy", from, {to...}, parts  copy entry from's character's settings to the others' (core/character_copy.h
//                      CopyPart bits: 1 layout, 2 hot buttons and socials, 4 chat, 8 options, 16 client settings and
//                      keys, 32 the Lua scripts' autorun); the characters playing now are left out. "boxCopyUndo" undoes the last copy
//   "boxPasswords", password, {account...}  save one password for these accounts in the keyring
//   "character", name, c  the character it enters, on its world ("" choose at character select)
//   "addonInspect"     fetch the add-on link's manifest (addons.offer, the install card)
//   "addonInstall" [, "older"]  install the offer (the player said yes to what it asks); an offer older than the
//                      installed version (addons.offer.older) needs "older", the player's yes to going back;
//                      "addonCancel" drops it
//   "addonUpdate", n   update add-on n now (approves what it asks for more; overwrites the player's changes)
//   "addonRemove", n   remove add-on n (ask first; only the installed ones: never the server's)
//   "addonAuto", n, on  auto-update for add-on n
//   "addonFolder", n   open row n's folder; "addonPage" [, n]: its page (none: the offer's)
//   "addonStart", n    start the installed tool n (its row's canStart)
//   "addonCheck"       look for newer versions now
//   "addonRevoke", n   the server's compiled plugin n no longer runs there (consent "allowed")
//   "addonAskAgain", n the next visit asks again about the server's compiled plugin n (consent "denied")
//   "addonSuggestLook", src   open the install card of the suggestion whose source is src (addons.suggestions)
//   "addonSuggestLater", src  put the suggestion away until the next start; "addonSuggestNever", src: for good
//                             on this server
//   "addonBrowse" [, again]   fetch the store's list (addons.store) once a run; again: once more
//   "addonStoreLook", src     open the install card of the store's add-on whose source is src
// false when the action cannot go now (busy, not ready, no such row).
int LoginDo(lua_State* L) {
    UiHost& h = host_of(L);
    if (!h.login || plugin_window() || !h.trusted_ui) { // (LoginScreen)
        lua_pushboolean(L, 0);
        return 1;
    }
    ui::LoginView& v = *h.login;
    const std::string_view what = luaL_checkstring(L, 1);
    using A = ui::LoginAction;
    std::optional<A> action;
    bool ok = true;
    const bool picked = v.selected >= 0 && v.selected < static_cast<int>(v.profiles.size());
    const ui::UpdateNotice& u = v.update;
    if (what == "quit") {
        action = A::Quit;
    } else if (what == "updateDownload") {
        ok = (u.state == "available" && u.has_package) || u.state == "failed";
        if (ok) action = A::UpdateDownload;
    } else if (what == "updateRestart") {
        ok = u.state == "ready" && u.can_restart;
        if (ok) action = A::UpdateRestart;
    } else if (what == "updateSkip") {
        ok = u.state == "available";
        if (ok) action = A::UpdateSkip;
    } else if (what == "updateNotes") {
        ok = !u.notes.empty() && !u.state.empty();
        if (ok) action = A::UpdateNotes;
    } else if (what == "openProject") {
        ok = !v.project_page.empty();
        if (ok) action = A::OpenProject;
    } else if (what.starts_with("addon")) {
        // (the action and its argument checked before `name` is made: a Lua error longjmps past destructors)
        static constexpr std::string_view kAddonActions[] = {"addonInspect", "addonInstall", "addonCancel",
                                                             "addonCheck",   "addonUpdate",  "addonRemove",
                                                             "addonAuto",    "addonFolder",  "addonPage",
                                                             "addonRevoke",  "addonAskAgain", "addonSuggestLook",
                                                             "addonSuggestLater", "addonSuggestNever",
                                                             "addonBrowse",  "addonStoreLook", "addonStart", "addonEnabled"};
        if (std::find(std::begin(kAddonActions), std::end(kAddonActions), what) == std::end(kAddonActions))
            return luaL_error(L, "hs.LoginDo: no action %s", lua_tostring(L, 1));
        if (what != "addonBrowse") luaL_optstring(L, 2, ""); // (addonBrowse's is a flag: any value)
        ui::AddonsView& a = v.addons;
        const std::string name = what == "addonInspect" || what == "addonInstall" || what == "addonCancel" ||
                                         what == "addonCheck" || what == "addonBrowse"
                                     ? std::string()
                                     : std::string(luaL_optstring(L, 2, ""));
        const ui::AddonRowView* row = addon_row(a, name);
        if (what == "addonInspect") {
            ok = a.available && !a.inspecting && !a.link.empty();
            if (ok) action = A::AddonInspect;
        } else if (what == "addonInstall") {
            // An older version than the installed one goes in only when the call says that is meant ("older").
            const bool older = std::string_view(luaL_optstring(L, 2, "")) == "older";
            ok = a.offer.has_value() && a.offer->blocked.empty() && (!a.offer->older || older);
            if (ok) {
                a.choice_on = older;
                action = A::AddonInstall;
            }
        } else if (what == "addonCancel") {
            ok = a.offer.has_value();
            if (ok) action = A::AddonCancel;
        } else if (what == "addonCheck") {
            ok = a.available;
            if (ok) action = A::AddonCheck;
        } else if (what == "addonUpdate") {
            ok = row && row->can_update;
            if (ok) action = A::AddonUpdate;
        } else if (what == "addonRemove") {
            ok = row && row->group == "installed" && row->can_remove && !v.busy && !a.moving;
            if (ok) action = A::AddonRemove;
        } else if (what == "addonEnabled") {
            ok = row && row->group == "installed" && row->managed && !v.busy && !a.moving &&
                 lua_type(L, 3) == LUA_TBOOLEAN;
            if (ok) {
                a.choice_on = lua_toboolean(L, 3) != 0;
                action = A::AddonEnabled;
            }
        } else if (what == "addonAuto") {
            ok = row && row->group == "installed" && !a.moving;
            if (ok) {
                a.choice_on = lua_toboolean(L, 3) != 0;
                action = A::AddonAuto;
            }
        } else if (what == "addonRevoke" || what == "addonAskAgain") {
            // A server-provided or required installed plugin whose per-server consent the client exposes.
            const std::string_view wanted = what == "addonRevoke" ? "allowed" : "denied";
            ok = std::any_of(a.rows.begin(), a.rows.end(), [&](const ui::AddonRowView& r) {
                return (r.group == "server" || r.group == "installed") && r.kind == "plugin" &&
                       r.name == name && r.consent == wanted;
            });
            if (ok) action = what == "addonRevoke" ? A::AddonRevoke : A::AddonAskAgain;
        } else if (what.starts_with("addonSuggest")) {
            // A suggestion of the picked server's, by its source.
            ok = !v.busy && std::any_of(a.suggestions.begin(), a.suggestions.end(),
                                        [&](const ui::AddonSuggestionView& sg) {
                                            return sg.source == name && (!sg.required || what == "addonSuggestLook");
                                        });
            if (ok)
                action = what == "addonSuggestLook"    ? A::AddonSuggestLook
                         : what == "addonSuggestLater" ? A::AddonSuggestLater
                                                       : A::AddonSuggestNever;
        } else if (what == "addonBrowse") {
            ok = a.available && !a.browsing;
            if (ok) {
                a.choice_on = lua_toboolean(L, 2) != 0;
                action = A::AddonBrowse;
            }
        } else if (what == "addonStoreLook") {
            ok = a.available && !a.inspecting &&
                 std::any_of(a.store.begin(), a.store.end(), [&](const ui::AddonStoreItemView& it) {
                     return it.source == name && (it.state == "install" || it.state == "update");
                 });
            if (ok) action = A::AddonStoreLook;
        } else if (what == "addonStart") {
            ok = row && row->can_start;
            if (ok) action = A::AddonStart;
        } else if (what == "addonFolder") {
            ok = row && !row->folder.empty();
            if (ok) action = A::AddonFolder;
        } else { // addonPage
            ok = name.empty() ? a.offer && !a.offer->page.empty() : row && !row->page.empty();
            if (ok) action = A::AddonPage;
        }
        if (ok) a.choice = name;
    } else if (v.busy) {
        ok = false;
    } else if (what == "login") {
        ok = login_ready(v);
        if (ok) action = A::Submit;
    } else if (what == "resume_token") {
        ok = v.session_ticket_available;
        if (ok) action = A::ResumeToken;
    } else if (what == "select") {
        if (!v.transient) ui::select_profile(v, index_arg(L, 2, v.profiles.size()));
        else ok = false;
    } else if (what == "new") {
        if (!v.transient) ui::new_profile(v);
        else ok = false;
    } else if (what == "save") {
        ok = !v.transient && !v.host.empty();
        if (ok) action = A::Save;
    } else if (what == "delete") {
        ok = !v.transient && picked;
        if (ok) action = A::Delete;
    } else if (what == "account") {
        ui::pick_account(v, luaL_checkstring(L, 2));
    } else if (what == "play") {
        if (!lua_isnoneornil(L, 2)) luaL_checkinteger(L, 2); // (before `quick` is made)
        const auto quick = ui::quick_characters(v);
        if (!lua_isnoneornil(L, 2)) v.quick_selected = index_arg(L, 2, quick.size());
        ok = v.quick_selected >= 0 && v.quick_selected < static_cast<int>(quick.size());
        if (ok) action = A::PlayCharacter;
    } else if (what == "gameFolder") {
        const int i = index_arg(L, 2, v.game_folders.size());
        ok = !v.game_folder_fixed && i > 0 && v.game_folders[static_cast<std::size_t>(i)].usable; // 1: in use already
        if (ok) {
            v.game_choice = v.game_folders[static_cast<std::size_t>(i)].path;
            action = A::UseGameFolder;
        }
    } else if (what == "browse") {
        ok = !v.game_folder_fixed;
        if (ok) action = A::BrowseGameFolder;
    } else if (what == "openAssets") {
        ok = picked;
        if (ok) action = A::OpenAssets;
    } else if (what.starts_with("box")) {
        ok = picked && box_do(L, v, what, action);
    } else if (what == "triunePatchCheck") {
        ok = v.triune_patcher.enabled && !v.triune_patcher.running && !v.busy;
        if (ok) action = A::TriunePatchCheck;
    } else if (what == "triunePatchUpdate") {
        ok = v.triune_patcher.enabled && !v.triune_patcher.running && !v.busy;
        if (ok) action = A::TriunePatchUpdate;
    } else if (what == "triunePatchScan") {
        ok = v.triune_patcher.enabled && !v.triune_patcher.running && !v.busy;
        if (ok) action = A::TriunePatchScan;
    } else if (what == "triunePatchCancel") {
        ok = v.triune_patcher.enabled && v.triune_patcher.running;
        if (ok) action = A::TriunePatchCancel;
    } else if (what == "triunePatchChannel") {
        ok = v.triune_patcher.enabled && !v.triune_patcher.running;
        if (ok) {
            const std::string ch = luaL_optstring(L, 2, "live");
            v.triune_patcher.channel = (ch == "test") ? "test" : "live";
            action = A::TriunePatchChannel;
        }
    } else if (what == "forget") {
        ok = account_named(v, luaL_checkstring(L, 2)) != nullptr;
        if (ok) {
            v.account_choice = luaL_checkstring(L, 2);
            action = A::ForgetAccount;
        }
    } else if (what == "world" || what == "character") {
        SavedAccount* a = account_named(v, luaL_checkstring(L, 2));
        ok = a != nullptr && picked;
        if (ok && what == "world") {
            // as the client's World list: the account's character there, the one entered last, else the first seen
            std::string w = luaL_optstring(L, 3, "");
            a->world = w;
            a->character.clear();
            if (!w.empty())
                for (const auto& c : a->characters)
                    if (c.world == w && a->character.empty()) a->character = c.name;
        } else if (ok) {
            // as the client's Character list: the world goes with the character (the account's own world first
            // when the name is on several)
            std::string c = luaL_optstring(L, 3, "");
            const SavedCharacter* pick = nullptr;
            for (const auto& sc : a->characters)
                if (sc.name == c && (!pick || sc.world == a->world)) pick = &sc;
            a->character.clear();
            if (pick) {
                a->character = pick->name;
                a->world = pick->world;
            }
        }
        if (ok) action = A::AccountsChanged;
    } else {
        return luaL_error(L, "hs.LoginDo: no action %s", lua_tostring(L, 1));
    }
    if (action) h.login_action = static_cast<int>(*action);
    lua_pushboolean(L, ok);
    return 1;
}

// ---------------------------------------------------------------- box set launch

// view = hs.BoxLaunch([revision])   -- the box set launched from this window (app/box_launcher.h), on any screen;
// nil when there is none. revision: as hs.LoginScreen's.
// view: revision, set (its name), queued (windows still wait: Stop can go), waiting, loading, inWorld, failed,
//   rows {username, character, world, tag, state ("waiting", "starting", "loggingIn", "retrying", "serverSelect",
//   "characterSelect", "entering", "inWorld", "atLogin", "exited", "crashed"), note, self (this window), running,
//   launches}.
int BoxLaunch(lua_State* L) {
    UiHost& h = host_of(L);
    if (!h.box_launch || plugin_window() || !h.trusted_ui) {
        lua_pushnil(L);
        return 1;
    }
    const ui::BoxLaunchView& v = *h.box_launch;
    return push_view(L, 1, [&v](auto& o) {
        o.str("set", v.set);
        o.boolean("queued", v.queued);
        o.integer("waiting", v.waiting);
        o.integer("loading", v.loading);
        o.integer("inWorld", v.in_world);
        o.integer("failed", v.failed);
        o.table();
        for (std::size_t i = 0; i < v.rows.size(); ++i) {
            const ui::BoxLaunchRow& r = v.rows[i];
            o.table();
            o.str("username", r.username);
            o.str("character", r.character);
            o.str("world", r.world);
            o.str("tag", r.tag);
            o.str("state", r.state);
            o.str("note", r.note);
            o.boolean("self", r.self);
            o.boolean("running", r.running);
            o.integer("launches", r.launches);
            o.close(i);
        }
        o.close("rows");
    });
}

// ok = hs.BoxLaunchDo(action [, i]): the launch's buttons. "focus", i brings window i to the front; "relaunch", i
// starts a window that ended (or was left out) again; "skip", i leaves a waiting one out; "close", i closes one (in
// the world it camps to the desktop); "stop" starts no more; "closeAll" closes every window but this one; "clear"
// puts away a launch that has ended. False when there is no launch or no such row.
int BoxLaunchDo(lua_State* L) {
    UiHost& h = host_of(L);
    if (!h.box_launch || plugin_window() || !h.trusted_ui) {
        lua_pushboolean(L, 0);
        return 1;
    }
    using A = ui::BoxLaunchAction;
    const std::string_view what = luaL_checkstring(L, 1);
    const int i = index_arg(L, 2, h.box_launch->rows.size());
    std::optional<A> action;
    if (what == "focus") action = A::Focus;
    else if (what == "relaunch") action = A::Relaunch;
    else if (what == "skip") action = A::Skip;
    else if (what == "close") action = A::Close;
    else if (what == "stop") action = A::Stop;
    else if (what == "closeAll") action = A::CloseAll;
    else if (what == "clear") action = A::Clear;
    else return luaL_error(L, "hs.BoxLaunchDo: no action %s", lua_tostring(L, 1));
    const bool needs_row = *action == A::Focus || *action == A::Relaunch || *action == A::Skip || *action == A::Close;
    const bool ok = !needs_row || i >= 0;
    if (ok) h.box_launch_action = {static_cast<int>(*action), i};
    lua_pushboolean(L, ok);
    return 1;
}

// ---------------------------------------------------------------- server select

// view = hs.ServerSelect([revision])   -- nil unless the client shows its server select; reading it draws the screen
// in the client's place (as the stock serverselect page's script did). revision: as hs.LoginScreen's.
// view: revision, busy, status {text, error}, server (the saved server's name), servers {name, status, canJoin,
//  favorite} (no player count: no UI shows one; the favourites first, then by name), selected (0: none), last (the
//  row of the world played last here, 0: none), addonHint (a world listed has an add-on the player does not have:
//  the sentence that says so, "" none; docs/addons.md "Suggested add-ons").
template <class Out>
void emit_server_select(Out& o, const UiHost& h, const ui::ServerSelectView& v) {
    o.boolean("busy", v.busy);
    emit_status(o, v.status);
    o.str("server", h.login_server);
    o.table();
    std::size_t last = 0;
    for (std::size_t i = 0; i < v.servers.size(); ++i) {
        const ui::ServerEntry& s = v.servers[i];
        o.table();
        o.str("name", s.name);
        o.str("status", s.status);
        o.boolean("canJoin", s.can_join);
        o.boolean("favorite", s.favorite);
        o.close(i);
        if (!h.last_server.empty() && s.name == h.last_server && last == 0) last = i + 1;
    }
    o.close("servers");
    o.integer("selected", v.selected >= 0 && v.selected < static_cast<int>(v.servers.size()) ? v.selected + 1 : 0);
    o.integer("last", static_cast<lua_Integer>(last));
    o.str("addonHint", v.addon_hint);
}

int ServerSelect(lua_State* L) {
    UiHost& h = host_of(L);
    if (!h.server_select || plugin_window()) {
        lua_pushnil(L);
        return 1;
    }
    mark(L, "serverselect");
    const ui::ServerSelectView& v = *h.server_select;
    return push_view(L, 1, [&h, &v](auto& o) { emit_server_select(o, h, v); });
}

// ok = hs.ServerSelectDo(action [, i]): "select", i; "play" [, i] (the picked world, or row i; only one that can be
// joined); "favorite", i (marks or unmarks row i as a favourite: the list is sorted again the next frame); "back" (to
// the login screen).
int ServerSelectDo(lua_State* L) {
    UiHost& h = host_of(L);
    bool ok = false;
    if (h.server_select && !plugin_window()) {
        ui::ServerSelectView& v = *h.server_select;
        const std::string_view what = luaL_checkstring(L, 1);
        if (what == "back") {
            h.server_select_action = static_cast<int>(ui::ServerSelectAction::Back);
            ok = true;
        } else if (what == "favorite") {
            const int i = index_arg(L, 2, v.servers.size());
            ok = i >= 0 && i < static_cast<int>(v.servers.size());
            if (ok) {
                v.favorite_row = i;
                h.server_select_action = static_cast<int>(ui::ServerSelectAction::Favorite);
            }
        } else if (what == "select" || what == "play") {
            if (!v.busy) {
                const int i = lua_isnoneornil(L, 2) ? v.selected : index_arg(L, 2, v.servers.size());
                ok = i >= 0 && i < static_cast<int>(v.servers.size());
                if (ok) v.selected = i;
                if (ok && what == "play") {
                    ok = v.servers[static_cast<std::size_t>(i)].can_join;
                    if (ok) h.server_select_action = static_cast<int>(ui::ServerSelectAction::Play);
                }
            }
        } else {
            return luaL_error(L, "hs.ServerSelectDo: no action %s", lua_tostring(L, 1));
        }
    }
    lua_pushboolean(L, ok);
    return 1;
}

// ---------------------------------------------------------------- character select

// view = hs.CharacterSelect([revision])   -- nil unless the client shows its character select; reading it draws the
// screen in the client's place. revision: as hs.LoginScreen's.
// view: revision, busy, status {text, error}, world (the world's name), server (the saved server's name), scene (the
//   model is drawn in the middle of the screen), selected (0: none), characters {name, level, race, raceName,
//   classes {ids}, className ("Shadow Knight / Cleric"), classShort ("SHD/CLR"), zone}.
template <class Out>
void emit_char_select(Out& o, const UiHost& h, const ui::CharacterSelectView& v) {
    o.boolean("busy", v.busy);
    emit_status(o, v.status);
    o.str("world", v.server_name);
    o.str("server", h.login_server);
    o.boolean("scene", v.scene);
    o.integer("selected", v.selected >= 0 && v.selected < static_cast<int>(v.characters.size()) ? v.selected + 1 : 0);
    o.table();
    for (std::size_t i = 0; i < v.characters.size(); ++i) {
        const ui::CharacterEntry& c = v.characters[i];
        o.table();
        o.str("name", c.name);
        o.integer("level", c.level);
        o.integer("race", c.race);
        o.str("raceName", game::race_name(c.race));
        o.table();
        for (std::size_t j = 0; j < c.classes.size(); ++j) o.item(j, static_cast<lua_Integer>(c.classes[j]));
        o.close("classes");
        o.str("className", game::class_list_name(c.classes));
        o.str("classShort", game::class_list_name(c.classes, true));
        o.str("zone", c.zone);
        o.boolean("canGoHome", c.can_go_home);
        o.str("homeQuestion", c.home_question);
        o.close(i);
    }
    o.close("characters");
}

int CharacterSelect(lua_State* L) {
    UiHost& h = host_of(L);
    if (!h.char_select || plugin_window()) {
        lua_pushnil(L);
        return 1;
    }
    mark(L, "CharacterListWnd");
    const ui::CharacterSelectView& v = *h.char_select;
    return push_view(L, 1, [&h, &v](auto& o) { emit_char_select(o, h, v); });
}

// ok = hs.CharacterSelectDo(action [, arg]): "select", i (the scene shows that character); "enter" [, i] (enter the
// world with the picked one, or row i); "create" (character creation); "delete" (the picked one, permanently: the
// shipped packs' own code asks first and this deletes; for any other caller this asks the client's confirmation
// naming the character, and only its Yes deletes); "home" (Return Home: the picked one enters the world in its home
// city, when its canGoHome allows; ask first with its homeQuestion); "back" / "logout" (to the login screen).
int CharacterSelectDo(lua_State* L) {
    UiHost& h = host_of(L);
    bool ok = false;
    if (h.char_select && !plugin_window()) {
        ui::CharacterSelectView& v = *h.char_select;
        const std::string_view what = luaL_checkstring(L, 1);
        using A = ui::CharacterSelectAction;
        std::optional<A> action;
        const bool picked = v.selected >= 0 && v.selected < static_cast<int>(v.characters.size());
        if (what == "back") action = A::Back;
        else if (what == "logout") action = A::Logout;
        else if (v.busy) {
        } else if (what == "select" || what == "enter") {
            const int i = lua_isnoneornil(L, 2) ? v.selected : index_arg(L, 2, v.characters.size());
            ok = i >= 0 && i < static_cast<int>(v.characters.size());
            if (ok) v.selected = i;
            if (ok && what == "enter") action = A::EnterWorld;
        } else if (what == "create") action = A::Create;
        else if (what == "delete") {
            // Deleting is permanent, so the client owns the question. The shipped packs' own code asks first in its
            // own look (ui/*/charselect.lua) and takes this as its answer; any other caller (a script or plugin window
            // under a shipped pack, any code of an interface Hailstone does not ship) gets the client's own window
            // naming the character (ask_client_confirm), which no Lua code can answer, and only its Yes deletes, and
            // only while the same character is still picked.
            if (picked && h.trusted_ui && ui::lua::pack_code(L)) action = A::Delete;
            else if (picked && !confirm_open(h)) {
                core::cxx_guard(L, [&h, &v] {
                    std::string name = v.characters[static_cast<std::size_t>(v.selected)].name;
                    UiHost::Confirm c;
                    c.text = "Delete " + name + " permanently? This cannot be undone.";
                    c.done = [&h, name = std::move(name)](bool yes) {
                        const ui::CharacterSelectView* now = h.char_select;
                        if (!yes || !now || now->busy || now->selected < 0 ||
                            now->selected >= static_cast<int>(now->characters.size()) ||
                            now->characters[static_cast<std::size_t>(now->selected)].name != name)
                            return;
                        h.char_select_action = static_cast<int>(A::Delete);
                    };
                    ask_client_confirm(h, std::move(c));
                });
                ok = true;
            }
        } else if (what == "home") {
            if (picked && v.characters[static_cast<std::size_t>(v.selected)].can_go_home) action = A::ReturnHome;
        } else {
            return luaL_error(L, "hs.CharacterSelectDo: no action %s", lua_tostring(L, 1));
        }
        if (action) {
            h.char_select_action = static_cast<int>(*action);
            ok = true;
        }
    }
    lua_pushboolean(L, ok);
    return 1;
}


// ---------------------------------------------------------------- character creation

constexpr const char* kStatNames[7] = {"Strength", "Dexterity", "Agility", "Stamina", "Intelligence", "Wisdom", "Charisma"};
constexpr const char* kStatShort[7] = {"STR", "DEX", "AGI", "STA", "INT", "WIS", "CHA"};

template <class Out>
void emit_choices(Out& o, const char* key, const std::vector<std::uint32_t>& ids, std::uint32_t current,
                  const char* index_key, const auto& name_of) {
    o.table();
    int at = 0;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        o.table();
        o.integer("id", ids[i]);
        o.str("name", name_of(ids[i]));
        o.close(i);
        if (ids[i] == current) at = static_cast<int>(i + 1);
    }
    o.close(key);
    o.integer(index_key, at);
}

template <class Out>
void emit_char_create(Out& o, const ui::CharacterCreateView& v) {
    const ui::CreateOption* opt = v.option >= 0 && v.option < static_cast<int>(v.options.size())
                                      ? &v.options[static_cast<std::size_t>(v.option)]
                                      : nullptr;
    const std::uint32_t deity = opt ? opt->deity : 0, city = opt ? opt->start_zone : 0;
    o.boolean("busy", v.busy);
    emit_status(o, v.status);
    o.boolean("scene", v.scene);
    o.str("name", v.name);
    o.boolean("namePending", v.name_pending);
    o.integer("gender", v.gender);
    o.integer("race", v.race);
    o.str("raceName", game::race_name(v.race));
    o.integer("class", opt ? v.class_id : 0);
    o.str("className", opt ? game::class_name(v.class_id) : std::string());
    o.integer("deity", deity);
    o.str("deityName", opt ? ui::create_deity_label(v, deity) : std::string());
    o.integer("city", city);
    o.str("cityName", opt ? game::zone_long_name(city) : std::string());
    emit_choices(o, "races", ui::create_races(v), v.race, "raceIndex", [](std::uint32_t r) { return game::race_name(r); });
    emit_choices(o, "classes", ui::create_classes(v), v.class_id, "classIndex",
                 [](std::uint32_t c) { return game::class_name(c); });
    emit_choices(o, "deities", ui::create_deities(v), deity, "deityIndex",
                 [&v](std::uint32_t d) { return ui::create_deity_label(v, d); });
    emit_choices(o, "cities", ui::create_cities(v), city, "cityIndex",
                 [](std::uint32_t z) { return game::zone_long_name(z); });
    o.table();
    for (std::size_t i = 0; i < 7; ++i) {
        o.table();
        o.str("name", kStatNames[i]);
        o.str("short", kStatShort[i]);
        o.integer("value", v.stats[i]);
        o.integer("base", opt ? static_cast<lua_Integer>(opt->base[i]) : 0);
        o.integer("cap", ui::create_stat_cap(v, static_cast<int>(i)));
        o.boolean("favored", opt && opt->points[i] > 0);
        o.close(i);
    }
    o.close("stats");
    o.integer("pointsLeft", v.points_left);
    o.boolean("ready", ui::create_ready(v));
}

// view = hs.CharacterCreate()   -- nil unless the client shows its character creation (and not while the
// customization window is up on the model); reading it draws the screen in the client's place.
// view: busy, status {text, error}, scene (the model is drawn in the middle of the screen), name, namePending (a
//   random name is on its way), gender (0 male, 1 female), race, raceName, class, className, deity, deityName,
//   city, cityName (ids and names; 0 / "" none), races, classes, deities, cities ({id, name} each: the race's
//   classes, the deities of race and class, the start cities of the deity), raceIndex, classIndex, deityIndex,
//   cityIndex (1-based rows of those lists, 0 none), stats {name, short, value, base, cap, favored (the class puts
//   points in it)}, pointsLeft, ready (Create can go: a name of 4 letters or more, every point spent).
int CharacterCreate(lua_State* L) {
    UiHost& h = host_of(L);
    if (!h.char_create_view || plugin_window()) {
        lua_pushnil(L);
        return 1;
    }
    // (kept from the client while the customization window is up too: the client's screen would show for a frame
    // as that window hides)
    mark(L, "CharacterCreateScreen");
    if (h.customization_shown) {
        lua_pushnil(L);
        return 1;
    }
    ui::CharacterCreateView& v = *h.char_create_view;
    core::cxx_guard(L, [&v] { ui::create_normalize(v); });
    return push_recorded(L, [&v](auto& o) { emit_char_create(o, v); });
}

// text, title = hs.CharacterCreateHelp(kind, id): the game's description of a choice (dbstr_us.txt, as the stock
// page's help box: a race's type 8, a class's 9, a stat's 10, a deity's 14, a start city's 15) and its name. kind:
// "race", "class", "deity", "city" (by id) or "stat" (1..7, STR..CHA). "" when the game folder has none.
int CharacterCreateHelp(lua_State* L) {
    UiHost& h = host_of(L);
    const std::string_view kind = luaL_checkstring(L, 1);
    const lua_Integer id = luaL_checkinteger(L, 2);
    // (the kind checked before a C++ object is made: a Lua error longjmps past destructors)
    if (kind != "race" && kind != "class" && kind != "deity" && kind != "city" && kind != "stat")
        return luaL_error(L, "hs.CharacterCreateHelp: no kind %s", lua_tostring(L, 1));
    // The two texts in a box the state owns, made inside cxx_guard: the first push could raise with the second
    // alive in this frame (core/lua_keep.h).
    struct Help {
        std::string text, title;
    };
    Help& help = core::lua_keep<Help>(L);
    core::cxx_guard(L, [&] {
        std::uint32_t type = 0, key = 0;
        if (id >= 0 && id <= 0xffff) key = static_cast<std::uint32_t>(id);
        if (kind == "race") type = 8, help.title = game::race_name(key);
        else if (kind == "class") type = 9, help.title = game::class_name(key);
        else if (kind == "deity") {
            type = 14;
            if (h.char_create_view) help.title = ui::create_deity_label(*h.char_create_view, key);
        } else if (kind == "city") type = 15, help.title = game::zone_long_name(key);
        else { // stat
            if (id < 1 || id > 7) key = 0, type = 0;
            else type = 10, key = static_cast<std::uint32_t>(id - 1), help.title = kStatNames[key];
        }
        if (type && h.conn && !plugin_window()) help.text = h.conn->strings().db_string(key, type);
    });
    lua_pushlstring(L, help.text.data(), help.text.size());
    lua_pushlstring(L, help.title.data(), help.title.size());
    return 2;
}

// ok = hs.CharacterCreateDo(action [, value]): what the creation's controls do.
//   "name", text       the name as typed (the client keeps letters only and capitalises it on Create)
//   "randomName"       asks the server for a name for the race and gender (OP_RandomNameGenerator); it fills name
//   "race", id         a race of races; "class", id: a class of classes; "gender", 0 / 1
//   "deity", id        a deity of deities (the city stays when it still goes with it); "city", id: a city of cities
//   "statUp", i / "statDown", i / "statMax", i   stat i (1..7): one point in, one back, as many as it takes
//   "resetStats"       every stat back to its base, every point to spend again
//   "appearance"       the customization window on the model (with the scene)
//   "create"           sends the character (only when view.ready)
//   "cancel"           back to the character select
// A race, class or deity resets the stats. false when the action cannot go now (busy, no such choice).
int CharacterCreateDo(lua_State* L) {
    UiHost& h = host_of(L);
    bool ok = false;
    if (h.char_create_view && !plugin_window()) {
        ui::CharacterCreateView& v = *h.char_create_view;
        const std::string_view what = luaL_checkstring(L, 1);
        using A = ui::CharacterCreateAction;
        std::optional<A> action;
        auto in = [](const std::vector<std::uint32_t>& ids, lua_Integer id) {
            return std::find(ids.begin(), ids.end(), static_cast<std::uint32_t>(id)) != ids.end();
        };
        auto stat = [&]() {
            lua_Integer i = luaL_checkinteger(L, 2);
            return i >= 1 && i <= 7 ? static_cast<int>(i - 1) : -1;
        };
        ui::create_normalize(v);
        if (what == "cancel") {
            if (!v.busy) action = A::Cancel;
        } else if (v.busy) {
        } else if (what == "name") {
            std::string t = luaL_checkstring(L, 2);
            if (t.size() > 64) t.resize(64);
            v.name = std::move(t);
            ok = true;
        } else if (what == "randomName") {
            if (h.conn && !v.name_pending) {
                h.conn->request_random_name(v.race, v.gender);
                v.name_pending = ok = true;
            }
        } else if (what == "race") {
            lua_Integer id = luaL_checkinteger(L, 2);
            if ((ok = in(ui::create_races(v), id))) v.race = static_cast<std::uint32_t>(id);
        } else if (what == "class") {
            lua_Integer id = luaL_checkinteger(L, 2);
            if ((ok = in(ui::create_classes(v), id))) v.class_id = static_cast<std::uint32_t>(id);
        } else if (what == "gender") {
            lua_Integer g = luaL_checkinteger(L, 2);
            if ((ok = g == 0 || g == 1)) v.gender = static_cast<std::uint32_t>(g);
        } else if (what == "deity") {
            lua_Integer id = luaL_checkinteger(L, 2);
            ok = in(ui::create_deities(v), id) && ui::create_set_deity(v, static_cast<std::uint32_t>(id));
        } else if (what == "city") {
            lua_Integer id = luaL_checkinteger(L, 2);
            ok = in(ui::create_cities(v), id) && ui::create_set_city(v, static_cast<std::uint32_t>(id));
        } else if (what == "statUp") {
            ok = ui::create_stat_up(v, stat());
        } else if (what == "statDown") {
            ok = ui::create_stat_down(v, stat());
        } else if (what == "statMax") {
            ok = ui::create_stat_max(v, stat());
        } else if (what == "resetStats") {
            ui::create_reset_stats(v);
            ok = true;
        } else if (what == "appearance") {
            if (v.scene) action = A::Appearance;
        } else if (what == "create") {
            if (ui::create_ready(v)) action = A::Create;
        } else {
            return luaL_error(L, "hs.CharacterCreateDo: no action %s", lua_tostring(L, 1));
        }
        ui::create_normalize(v);
        if (action) {
            h.char_create_action = static_cast<int>(*action);
            ok = true;
        }
    }
    lua_pushboolean(L, ok);
    return 1;
}

} // namespace

void register_pregame_api(lua_State* L, UiHost& host, ScreenReplacements& screens) {
    static const luaL_Reg fns[] = {{"BoxLaunch", BoxLaunch}, {"BoxLaunchDo", BoxLaunchDo},
                                   {"LoginScreen", LoginScreen},         {"LoginSet", LoginSet},
                                   {"LoginDo", LoginDo},                 {"ServerSelect", ServerSelect},
                                   {"ServerSelectDo", ServerSelectDo},   {"CharacterSelect", CharacterSelect},
                                   {"CharacterSelectDo", CharacterSelectDo}, {"CharacterCreate", CharacterCreate},
                                   {"CharacterCreateHelp", CharacterCreateHelp},
                                   {"CharacterCreateDo", CharacterCreateDo}, {nullptr, nullptr}};
    lua_pushlightuserdata(L, &host);
    lua_pushlightuserdata(L, &screens);
    luaL_setfuncs(L, fns, 2);
}

} // namespace hailstone::app
