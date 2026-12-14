#include "desktop.hpp"

#include "util.hpp"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <regex>
#include <set>
#include <sstream>

namespace lsm::lnx {

namespace fs = std::filesystem;

namespace {

std::string env_or(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : fallback;
}
std::string home() { return env_or("HOME", "/tmp"); }
std::string data_home() { return env_or("XDG_DATA_HOME", home() + "/.local/share"); }
std::string config_home() { return env_or("XDG_CONFIG_HOME", home() + "/.config"); }

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool on_path(const std::string& cmd) {
    for (std::string dir : {"/usr/local/bin", "/usr/bin", "/bin"})
        if (access((dir + "/" + cmd).c_str(), X_OK) == 0) return true;
    std::istringstream path(env_or("PATH", ""));
    for (std::string dir; std::getline(path, dir, ':');)
        if (!dir.empty() && access((dir + "/" + cmd).c_str(), X_OK) == 0) return true;
    return false;
}

// KEY=value and KEY="value" lines (os-release, user-dirs.dirs).
std::map<std::string, std::string> shell_vars(const std::string& file) {
    std::map<std::string, std::string> kv;
    std::istringstream in(read_file(file));
    for (std::string line; std::getline(in, line);) {
        auto eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        std::string v = line.substr(eq + 1);
        if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) v = v.substr(1, v.size() - 2);
        kv[line.substr(0, eq)] = v;
    }
    return kv;
}

// Quote one Exec argument per the Desktop Entry spec, then escape it as a string value.
std::string desktop_exec_arg(const std::string& s) {
    std::string q = "\"";
    for (char c : s) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') q += '\\';
        q += c;
    }
    q += '"';
    std::string out;
    for (char c : q) {
        if (c == '\\') out += "\\\\";
        else if (c == '%') out += "%%";
        else out += c;
    }
    return out;
}

// A desktop entry value on one line.
std::string entry_value(std::string s) {
    for (char& c : s)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';
    return s;
}

// The freedesktop menu category for a macOS app category.
std::string menu_category(const std::string& mac) {
    if (mac == "developer-tools") return "Development;";
    if (mac == "graphics-design" || mac == "photography") return "Graphics;";
    if (mac == "music" || mac == "video" || mac == "entertainment") return "AudioVideo;";
    if (mac == "productivity" || mac == "business" || mac == "finance" || mac == "reference") return "Office;";
    if (mac == "education") return "Education;";
    if (mac == "social-networking" || mac == "news") return "Network;";
    if (mac.rfind("games", 0) == 0 || mac.find("-games") != std::string::npos) return "Game;";
    return "Utility;";
}

std::string app_name(const std::string& id, const MacApp* app) { return app && !app->name.empty() ? app->name : id; }

// The entry's file. Launchers made before the rename keep their name so pinned IDs still work.
std::string entry_file(const HostDesktop& d, const std::string& id) {
    std::string legacy = d.apps_dir + "/wsm-" + id + ".desktop";
    return fs::exists(legacy) ? legacy : d.apps_dir + "/lsm-" + id + ".desktop";
}
std::string entry_id(const HostDesktop& d, const std::string& id) { return fs::path(entry_file(d, id)).filename().string(); }
std::string desktop_icon_file(const HostDesktop& d, const std::string& id) { return d.desktop_dir + "/lsm-" + id + ".desktop"; }

std::string fallback_icon() {
    const std::string self = self_dir();
    const fs::path packaged = fs::path(self) / "../share/icons/hicolor/scalable/apps/lsm-mac.svg";
    const std::string source_icon = LSM_SOURCE_DIR "/assets/branding/lsm-mac.svg";
    const char* appimage = std::getenv("APPIMAGE");
    std::error_code ec;
    // Inside an AppImage the packaged icon is in a mount that goes away: keep a copy.
    if (fs::exists(packaged) && appimage && *appimage) {
        std::string icon = lsm_root() + "/icons/lsm-mac.svg";
        fs::create_directories(lsm_root() + "/icons", ec);
        fs::copy_file(packaged, icon, fs::copy_options::overwrite_existing, ec);
        return ec ? "lsm-mac" : icon;
    }
    if (fs::exists(packaged)) return fs::weakly_canonical(packaged, ec).string();
    return fs::exists(source_icon) ? source_icon : "lsm-mac";
}

std::string entry_text(const std::string& id, const MacApp* app) {
    std::string icon = icon_file(id);
    if (!fs::exists(icon)) icon = fallback_icon();
    const std::string name = entry_value(app_name(id, app));
    return "[Desktop Entry]\nType=Application\nName=" + name + "\nGenericName=macOS app\nComment=" + name +
           " for macOS, through LSM\nExec=" + desktop_exec_arg(lsm_command()) + " open " + id + "\nIcon=" + icon +
           "\nTerminal=false\nCategories=" + menu_category(app ? app->category : "") +
           "\nKeywords=macOS;Mac;\nStartupWMClass=lsm-mac\nX-LSM-Bundle=" + id + "\n";
}

// Tell the desktop its menu changed where it doesn't watch the folder itself.
void menu_changed(const HostDesktop& d) {
    if (d.kind == DesktopKind::Kde) {
        if (on_path("kbuildsycoca6")) run({"kbuildsycoca6"}, nullptr, 30000);
        else if (on_path("kbuildsycoca5")) run({"kbuildsycoca5"}, nullptr, 30000);
    }
    if (on_path("update-desktop-database")) run({"update-desktop-database", d.apps_dir}, nullptr, 30000);
}

std::vector<std::string> gnome_favorites() {
    std::string out;
    if (run({"gsettings", "get", "org.gnome.shell", "favorite-apps"}, &out, 10000) != 0) return {};
    std::vector<std::string> ids;
    static const std::regex re("'([^']*)'");
    for (auto it = std::sregex_iterator(out.begin(), out.end(), re); it != std::sregex_iterator(); ++it) ids.push_back((*it)[1]);
    return ids;
}

bool set_gnome_favorites(const std::vector<std::string>& ids, std::string& err) {
    std::string v = "[";
    for (size_t i = 0; i < ids.size(); ++i) v += (i ? ", '" : "'") + ids[i] + "'";
    v += "]";
    std::string out;
    if (run({"gsettings", "set", "org.gnome.shell", "favorite-apps", v}, &out, 10000) != 0) { err = "gsettings: " + out; return false; }
    return true;
}

std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> w;
    std::istringstream in(s);
    for (std::string x; in >> x;) w.push_back(x);
    return w;
}

std::vector<std::string> login_apps() {
    std::vector<std::string> ids;
    for (auto& w : words(setting("login-apps")))
        if (valid_bundle_id(w)) ids.push_back(w);
    return ids;
}

std::string shortcut_key(const std::string& id) { return "shortcut." + id; }

// The command a Hyprland binding or start hook runs: in its own systemd scope under uwsm.
std::string hypr_command(const HostDesktop& d, const std::string& args) {
    std::string c = sh_quote(lsm_command()) + " " + args;
    return d.xdg_autostart && on_path("uwsm-app") ? "uwsm-app -- " + c : c;
}

std::string login_args() {
    std::string a = "run";
    for (auto& id : login_apps()) a += " " + id;
    return a;
}

bool wants_login_start() { return start_at_login() || !login_apps().empty(); }

// Lua long string that the text can't end early.
std::string lua_str(const std::string& s) {
    std::string eq = "=";
    while (s.find("]" + eq + "]") != std::string::npos) eq += "=";
    return "[" + eq + "[" + s + "]" + eq + "]";
}

// Rewrites LSM's own Hyprland file (shortcuts, and the login start where XDG autostart doesn't
// run), hooks it into the user's config once, and reloads Hyprland.
bool write_hypr(const HostDesktop& d, std::string& err) {
    if (d.kind != DesktopKind::Omarchy && d.kind != DesktopKind::Hyprland) return true;
    const std::string dir = fs::path(d.hypr_file).parent_path().string();
    const std::string main_cfg = dir + (d.hypr_lua ? "/hyprland.lua" : "/hyprland.conf");
    auto apps = load_catalog();
    std::string body;
    // Every saved shortcut, in a stable order.
    std::map<std::string, std::string> shortcuts;
    std::istringstream cfg(read_file(config_path()));
    for (std::string line; std::getline(cfg, line);) {
        auto eq = line.find('=');
        if (line.rfind("shortcut.", 0) != 0 || eq == std::string::npos) continue;
        std::string id = line.substr(9, line.find_first_of(" =", 9) - 9);
        if (std::string keys = normalize_shortcut(line.substr(eq + 1)); valid_bundle_id(id) && !keys.empty()) shortcuts[id] = keys;
    }
    for (auto& [id, keys] : shortcuts) {
        std::string name = app_name(id, find_app(apps, id)) + " (macOS)";
        std::string cmd = hypr_command(d, "open " + id);
        if (d.hypr_lua) {
            body += "hl.bind(" + lua_str(keys) + ", hl.dsp.exec_cmd(" + lua_str(cmd) + "), { description = " + lua_str(name) + " })\n";
        } else {
            std::replace(name.begin(), name.end(), ',', ' ');
            // "SUPER + ALT + S" -> mods "SUPER ALT", key "S".
            auto plus = keys.rfind(" + ");
            std::string mods, key = keys.substr(plus + 3);
            for (auto& w : words(keys.substr(0, plus)))
                if (w != "+") mods += (mods.empty() ? "" : " ") + w;
            body += "bindd = " + mods + ", " + key + ", " + name + ", exec, " + cmd + "\n";
        }
    }
    if (!d.xdg_autostart && wants_login_start()) {
        std::string cmd = hypr_command(d, login_args());
        body += d.hypr_lua ? "hl.on(\"hyprland.start\", function() hl.exec_cmd(" + lua_str(cmd) + ") end)\n"
                           : "exec-once = " + cmd + "\n";
    }
    // Nothing to bind or start, and never was: leave the user's config alone.
    if (body.empty() && !fs::exists(d.hypr_file)) return true;
    const std::string c = d.hypr_lua ? "-- " : "# ";
    std::string text = c + "Written by LSM (the LSM app, or `lsm app`). Changes here are overwritten.\n" + body;
    bool changed = false;
    if (read_file(d.hypr_file) != text) {
        if (!write_file(d.hypr_file, text)) { err = "couldn't write " + d.hypr_file; return false; }
        changed = true;
    }
    // Load it from the user's config, once.
    if (!fs::exists(main_cfg)) { err = "no " + main_cfg + " to load " + d.hypr_file + " from"; return false; }
    std::string user = read_file(main_cfg);
    if (user.find(fs::path(d.hypr_file).filename().string()) == std::string::npos) {
        std::string hook = d.hypr_lua ? "\n-- LSM: shortcuts for Mac apps (written by LSM)\npcall(dofile, " + lua_str(d.hypr_file) + ")\n"
                                      : "\n# LSM: shortcuts for Mac apps (written by LSM)\nsource = " + d.hypr_file + "\n";
        if (!user.empty() && user.back() != '\n') hook = "\n" + hook;
        if (!write_file(main_cfg, user + hook)) { err = "couldn't add LSM's file to " + main_cfg; return false; }
        changed = true;
    }
    if (changed && !hyprland_signature().empty() && on_path("hyprctl")) run({"hyprctl", "reload"}, nullptr, 10000);
    return true;
}

// The one login entry: `lsm run [apps]`. One process, so several apps never race to start
// two sessions.
bool write_autostart(const HostDesktop& d, std::string& err) {
    const std::string file = config_home() + "/autostart/lsm.desktop";
    std::error_code ec;
    if (!d.xdg_autostart || !wants_login_start()) {
        fs::remove(file, ec);
    } else {
        std::string icon = fallback_icon();
        std::string text = "[Desktop Entry]\nType=Application\nName=LSM\nComment=Starts macOS for your Mac apps\nExec=" +
                           desktop_exec_arg(lsm_command()) + " " + login_args() + "\nIcon=" + icon +
                           "\nTerminal=false\nX-GNOME-Autostart-enabled=true\nX-GNOME-Autostart-Delay=5\n";
        if (read_file(file) != text && !write_file(file, text)) { err = "couldn't write " + file; return false; }
    }
    return write_hypr(d, err);
}

// The keys bound to the app launcher, by the binding's description (Omarchy 4: "Apps menu" on
// Super+Alt+Space; older Omarchy: "Launch apps" on Super+Space).
std::string hypr_launcher_keys() {
    std::string out;
    if (hyprland_signature().empty() || !on_path("hyprctl") || run({"hyprctl", "binds", "-j"}, &out, 5000) != 0) return {};
    static const std::regex obj("\\{[^{}]*\\}"), mm("\"modmask\":\\s*(\\d+)"), k("\"key\":\\s*\"([^\"]+)\""),
        desc("\"description\":\\s*\"([^\"]*)\"");
    for (auto it = std::sregex_iterator(out.begin(), out.end(), obj); it != std::sregex_iterator(); ++it) {
        std::string b = it->str();
        std::smatch m;
        if (!std::regex_search(b, m, desc)) continue;
        std::string dsc = lower(m[1]);
        if (dsc != "apps menu" && dsc != "launch apps" && dsc != "app launcher" && dsc != "application launcher") continue;
        if (!std::regex_search(b, m, mm)) continue;
        int mask = std::stoi(m[1]);
        if (!std::regex_search(b, m, k)) continue;
        std::string key = m[1], keys;
        if (mask & 64) keys += "Super+";
        if (mask & 4) keys += "Ctrl+";
        if (mask & 8) keys += "Alt+";
        if (mask & 1) keys += "Shift+";
        key = lower(key);
        if (!key.empty()) key[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(key[0])));
        return keys + key;
    }
    return {};
}

} // namespace

std::string lsm_command() {
    if (const char* a = std::getenv("APPIMAGE"); a && *a && fs::exists(a)) return a;
    if (std::string d = self_dir(); !d.empty() && access((d + "/lsm").c_str(), X_OK) == 0) return d + "/lsm";
    return "lsm";
}

std::string HostDesktop::kind_name() const {
    switch (kind) {
        case DesktopKind::Omarchy: return "Omarchy (Hyprland)";
        case DesktopKind::Hyprland: return "Hyprland";
        case DesktopKind::Gnome: return "GNOME";
        case DesktopKind::Kde: return "KDE Plasma";
        case DesktopKind::Xfce: return "Xfce";
        case DesktopKind::Cinnamon: return "Cinnamon";
        case DesktopKind::Mate: return "MATE";
        case DesktopKind::Other: break;
    }
    return desktop.empty() ? "an unknown desktop" : desktop;
}

std::string HostDesktop::menu_name() const {
    switch (kind) {
        case DesktopKind::Omarchy:
        case DesktopKind::Hyprland:
            return launcher_keys.empty() ? "your app launcher" : "the app launcher (" + launcher_keys + ")";
        case DesktopKind::Gnome: return "Activities";
        case DesktopKind::Kde: return "the application launcher";
        case DesktopKind::Xfce: case DesktopKind::Cinnamon: case DesktopKind::Mate: return "the Applications menu";
        default: return "your app launcher";
    }
}

std::string HostDesktop::pin_name() const {
    return lower(desktop).find("ubuntu") != std::string::npos ? "Ubuntu Dock" : "the dash";
}

HostDesktop detect_desktop() {
    HostDesktop d;
    auto os = shell_vars(fs::exists("/etc/os-release") ? "/etc/os-release" : "/usr/lib/os-release");
    d.distro_id = os["ID"];
    d.distro_like = os["ID_LIKE"];
    d.distro_name = os["PRETTY_NAME"].empty() ? os["NAME"] : os["PRETTY_NAME"];
    d.desktop = env_or("XDG_CURRENT_DESKTOP", "");
    std::set<std::string> tokens;
    std::istringstream ts(lower(d.desktop));
    for (std::string t; std::getline(ts, t, ':');) tokens.insert(t);
    const bool hypr = tokens.count("hyprland") || !hyprland_signature().empty();
    if (hypr) {
        d.kind = (d.distro_id == "omarchy" || fs::exists("/usr/share/omarchy") || fs::exists(data_home() + "/omarchy"))
                     ? DesktopKind::Omarchy : DesktopKind::Hyprland;
    } else if (tokens.count("gnome") || tokens.count("ubuntu") || tokens.count("pop")) {
        d.kind = DesktopKind::Gnome;
    } else if (tokens.count("kde")) {
        d.kind = DesktopKind::Kde;
    } else if (tokens.count("xfce")) {
        d.kind = DesktopKind::Xfce;
    } else if (tokens.count("x-cinnamon") || tokens.count("cinnamon")) {
        d.kind = DesktopKind::Cinnamon;
    } else if (tokens.count("mate")) {
        d.kind = DesktopKind::Mate;
    }
    d.apps_dir = data_home() + "/applications";
    auto dirs = shell_vars(config_home() + "/user-dirs.dirs");
    d.desktop_dir = dirs.count("XDG_DESKTOP_DIR") ? dirs["XDG_DESKTOP_DIR"] : "$HOME/Desktop";
    if (d.desktop_dir.rfind("$HOME", 0) == 0) d.desktop_dir = home() + d.desktop_dir.substr(5);
    const std::string hypr_dir = config_home() + "/hypr";
    d.hypr_lua = fs::exists(hypr_dir + "/hyprland.lua");
    d.hypr_file = hypr_dir + (d.hypr_lua ? "/lsm.lua" : "/lsm.conf");
    if (hypr) {
        // Under uwsm, systemd starts ~/.config/autostart. Plain Hyprland only runs its own exec hooks.
        // The answer, not the exit code: systemctl in a chroot ignores the query and exits 0.
        std::string active;
        d.xdg_autostart = on_path("systemctl") &&
                          run({"systemctl", "--user", "is-active", "xdg-desktop-autostart.target"}, &active, 5000) == 0 &&
                          active.rfind("active", 0) == 0;
        d.can_shortcut = on_path("hyprctl") || fs::exists(hypr_dir);
        d.launcher_keys = hypr_launcher_keys();
    }
    if (d.kind == DesktopKind::Gnome && on_path("gsettings")) {
        std::string out;
        d.can_pin = run({"gsettings", "writable", "org.gnome.shell", "favorite-apps"}, &out, 5000) == 0 && out.find("true") != std::string::npos;
    }
    switch (d.kind) {
        case DesktopKind::Kde: case DesktopKind::Xfce: case DesktopKind::Cinnamon: case DesktopKind::Mate:
            d.can_desktop_icon = true;
            break;
        case DesktopKind::Gnome:
            // Ubuntu's desktop icons extension; stock GNOME has no desktop icons.
            for (auto ext : {"ding@rastersoft.com", "gtk4-ding@smedius.gitlab.com"})
                d.can_desktop_icon |= fs::exists(std::string("/usr/share/gnome-shell/extensions/") + ext) ||
                                      fs::exists(data_home() + "/gnome-shell/extensions/" + ext);
            break;
        default: break;
    }
    return d;
}

AppIntegration integration(const HostDesktop& d, const std::string& id) {
    AppIntegration a;
    a.menu = fs::exists(entry_file(d, id));
    if (d.can_pin) {
        auto fav = gnome_favorites();
        a.pinned = std::find(fav.begin(), fav.end(), entry_id(d, id)) != fav.end();
    }
    a.desktop_icon = fs::exists(desktop_icon_file(d, id));
    auto login = login_apps();
    a.login = std::find(login.begin(), login.end(), id) != login.end();
    a.shortcut = normalize_shortcut(setting(shortcut_key(id)));
    return a;
}

bool set_menu(const HostDesktop& d, const std::string& id, const MacApp* app, bool on, std::string& err) {
    if (!valid_bundle_id(id)) { err = "expected a bundle id such as com.apple.Safari, got: " + id; return false; }
    const std::string file = entry_file(d, id);
    if (on) {
        if (!write_file(file, entry_text(id, app))) { err = "couldn't write " + file; return false; }
    } else {
        // The dash and the desktop point at this entry: take them away with it.
        if (d.can_pin && !set_pinned(d, id, app, false, err)) return false;
        if (!set_desktop_icon(d, id, app, false, err)) return false;
        std::error_code ec;
        fs::remove(file, ec);
        if (ec) { err = "couldn't remove " + file; return false; }
    }
    menu_changed(d);
    return true;
}

int update_entries(const HostDesktop& d, const std::vector<MacApp>& apps) {
    int n = 0;
    for (auto& a : apps) {
        for (const std::string& f : {entry_file(d, a.id), desktop_icon_file(d, a.id)}) {
            if (!fs::exists(f)) continue;
            std::string text = entry_text(a.id, &a);
            if (read_file(f) == text) continue;
            fs::perms p = fs::status(f).permissions();
            if (write_file(f, text, (p & fs::perms::owner_exec) != fs::perms::none ? 0755 : 0644)) ++n;
        }
    }
    if (n) menu_changed(d);
    return n;
}

bool set_pinned(const HostDesktop& d, const std::string& id, const MacApp* app, bool on, std::string& err) {
    if (!d.can_pin) { err = "pinning needs GNOME Shell (" + d.kind_name() + " is running)"; return false; }
    if (on && !fs::exists(entry_file(d, id)) && !set_menu(d, id, app, true, err)) return false;
    auto fav = gnome_favorites();
    const std::string eid = entry_id(d, id);
    auto it = std::find(fav.begin(), fav.end(), eid);
    if (on == (it != fav.end())) return true;
    if (on) fav.push_back(eid);
    else fav.erase(it);
    return set_gnome_favorites(fav, err);
}

bool set_desktop_icon(const HostDesktop& d, const std::string& id, const MacApp* app, bool on, std::string& err) {
    if (!valid_bundle_id(id)) { err = "not a bundle id: " + id; return false; }
    const std::string file = desktop_icon_file(d, id);
    std::error_code ec;
    if (!on) {
        fs::remove(file, ec);
        return true;
    }
    if (!d.can_desktop_icon) { err = d.kind_name() + " doesn't show launchers on the desktop"; return false; }
    // Desktops only run launchers that are executable, and GNOME and Xfce also want them marked trusted.
    if (!write_file(file, entry_text(id, app), 0755)) { err = "couldn't write " + file; return false; }
    if (on_path("gio")) {
        run({"gio", "set", file, "metadata::trusted", "true"}, nullptr, 5000);
        if (d.kind == DesktopKind::Xfce && on_path("sha256sum")) {
            std::string sum;
            if (run({"sha256sum", file}, &sum, 5000) == 0 && sum.size() >= 64)
                run({"gio", "set", "-t", "string", file, "metadata::xfce-exe-checksum", sum.substr(0, 64)}, nullptr, 5000);
        }
    }
    return true;
}

bool set_login(const HostDesktop& d, const std::string& id, bool on, std::string& err) {
    if (!valid_bundle_id(id)) { err = "not a bundle id: " + id; return false; }
    auto ids = login_apps();
    auto it = std::find(ids.begin(), ids.end(), id);
    if (on && it == ids.end()) ids.push_back(id);
    if (!on && it != ids.end()) ids.erase(it);
    std::string v;
    for (auto& i : ids) v += (v.empty() ? "" : " ") + i;
    if (!set_setting("login-apps", v)) { err = "couldn't write " + config_path(); return false; }
    return write_autostart(d, err);
}

bool start_at_login() { return setting("start-at-login") == "yes"; }

bool set_start_at_login(const HostDesktop& d, bool on, std::string& err) {
    if (!set_setting("start-at-login", on ? "yes" : "")) { err = "couldn't write " + config_path(); return false; }
    return write_autostart(d, err);
}

std::string normalize_shortcut(const std::string& keys) {
    std::string s = keys;
    for (char& c : s)
        if (c == '+' || c == ',') c = ' ';
    std::set<std::string> mods;
    std::string key;
    for (auto& w : words(s)) {
        std::string u = w;
        for (char& c : u) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (u == "SUPER" || u == "META" || u == "WIN" || u == "LOGO" || u == "MOD4") mods.insert("SUPER");
        else if (u == "CTRL" || u == "CONTROL") mods.insert("CTRL");
        else if (u == "ALT" || u == "MOD1") mods.insert("ALT");
        else if (u == "SHIFT") mods.insert("SHIFT");
        else if (key.empty()) key = u;
        else return {};
    }
    if (mods.empty() || key.empty()) return {};
    for (char c : key)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return {};
    std::string out;
    for (const char* m : {"SUPER", "CTRL", "ALT", "SHIFT"})
        if (mods.count(m)) out += std::string(m) + " + ";
    return out + key;
}

bool set_shortcut(const HostDesktop& d, const std::string& id, const MacApp* app, const std::string& keys, std::string& err) {
    (void)app;
    if (!valid_bundle_id(id)) { err = "not a bundle id: " + id; return false; }
    if (!d.can_shortcut) { err = "keyboard shortcuts need Hyprland (" + d.kind_name() + " is running)"; return false; }
    std::string norm;
    if (!keys.empty()) {
        norm = normalize_shortcut(keys);
        if (norm.empty()) { err = "a shortcut is one or more of SUPER, CTRL, ALT, SHIFT and one key, like SUPER + ALT + X"; return false; }
    }
    if (!set_setting(shortcut_key(id), norm)) { err = "couldn't write " + config_path(); return false; }
    return write_hypr(d, err);
}

std::string shortcut_conflict(const std::string& keys, const std::string& ignore_id) {
    std::string norm = normalize_shortcut(keys);
    if (norm.empty() || !on_path("hyprctl")) return {};
    int mask = 0;
    std::string key = norm.substr(norm.rfind(' ') + 1);
    if (norm.find("SHIFT") != std::string::npos) mask |= 1;
    if (norm.find("CTRL") != std::string::npos) mask |= 4;
    if (norm.find("ALT") != std::string::npos) mask |= 8;
    if (norm.find("SUPER") != std::string::npos) mask |= 64;
    const std::string own_desc = ignore_id.empty() ? "" : app_name(ignore_id, find_app(load_catalog(), ignore_id)) + " (macOS)";
    std::string out;
    if (run({"hyprctl", "binds", "-j"}, &out, 5000) != 0) return {};
    static const std::regex obj("\\{[^{}]*\\}");
    static const std::regex mm("\"modmask\":\\s*(\\d+)"), k("\"key\":\\s*\"([^\"]*)\""),
        desc("\"description\":\\s*\"((?:[^\"\\\\]|\\\\.)*)\""), arg("\"arg\":\\s*\"((?:[^\"\\\\]|\\\\.)*)\"");
    for (auto it = std::sregex_iterator(out.begin(), out.end(), obj); it != std::sregex_iterator(); ++it) {
        std::string b = it->str();
        std::smatch m;
        if (!std::regex_search(b, m, mm) || std::stoi(m[1]) != mask) continue;
        if (!std::regex_search(b, m, k) || lower(m[1]) != lower(key)) continue;
        std::string a = std::regex_search(b, m, arg) ? std::string(m[1]) : "";
        std::string dsc = std::regex_search(b, m, desc) ? std::string(m[1]) : "";
        // The app's own binding: by its command (hyprland.conf), or by its description (Lua
        // bindings list a function reference as their argument).
        if (!ignore_id.empty() && ((a.size() >= ignore_id.size() + 6 &&
                                    a.compare(a.size() - ignore_id.size() - 6, std::string::npos, " open " + ignore_id) == 0) ||
                                   dsc == own_desc))
            continue;
        if (a.rfind("__lua", 0) == 0 || std::all_of(a.begin(), a.end(), ::isdigit)) a.clear();
        return dsc.empty() ? (a.empty() ? "another binding" : a) : dsc;
    }
    return {};
}

} // namespace lsm::lnx
