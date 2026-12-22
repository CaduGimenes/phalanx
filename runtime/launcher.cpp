// The start-up launcher, drawn with Dear ImGui in the game window (see launcher.h). Tabs: Game and display, Controls (keyboard / mouse
// bindings), Controller, Quality. Choosing a disc image copies its files once (xiso_extract); a game not yet translated for this computer is
// prepared here (prepare.c) with its progress and log. STW_NOLAUNCHER skips it; Alt held at start (or "show at startup") brings it back.
#include "launcher.h"
#include <atomic>
#include <math.h>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>
#include "imgui.h"
#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_sdlgpu3.h"
extern "C" {
#include "input.h"
#include "paths.h"
#include "plat.h"
#include "prepare.h"
#include "update.h"
#include "xiso.h"
}

extern "C" int stw_launcher_wanted(void) {
    char err[256];
    if (getenv("STW_HEADLESS")) return 0;
    if ((!stw_game_valid(stw_game_root(), err, sizeof err) || !stw_lifted_ready()) && !getenv("STW_NOLAUNCHER")) return 1;   // nothing to play yet: the disc gets chosen here
    if (getenv("STW_NOLAUNCHER")) return 0;
    if (SDL_GetModState() & SDL_KMOD_ALT) return 1;
    return stw_settings_get().show_launcher;
}

namespace {

// ---- background jobs (disc copy, preparation): their state, shared with the UI thread ----
struct Job {
    std::mutex mu;
    std::atomic<bool> busy{false};
    std::atomic<int> cancel{0};
    std::atomic<bool> finished{false};
    int rc = 0;
    std::string status, error, step;
    double progress = 0;
    std::vector<std::string> log;
};
Job copy_job, prep_job;

std::string g_message;               // a modal message (errors)
std::string g_picked;                // a path from the file dialogs, handed to the UI thread
std::mutex g_pick_mu;

double sens_from_slider(double t) { return 0.0333 * pow(60.0, t); }          // 0..1 -> 25%..1500%; 100% = the default 0.1333
double slider_from_sens(double v) { return log(v / 0.0333) / log(60.0); }

int extract_cb(uint64_t done, uint64_t total, const char *name, void *) {     // extraction thread
    std::lock_guard<std::mutex> l(copy_job.mu);
    copy_job.progress = total ? (double)done / (double)total : 0;
    char b[400];
    snprintf(b, sizeof b, "Copying game files: %.0f%%   %s", copy_job.progress * 100, name);
    copy_job.status = b;
    return copy_job.cancel.load();
}

void use_game_root(const char *root, const char *iso) {
    StwSettings c = stw_settings_get();
    snprintf(c.game_root, sizeof c.game_root, "%s", root);
    snprintf(c.iso, sizeof c.iso, "%s", iso);
    stw_settings_put(&c);
    stw_set_game_root(root);
}

void start_prepare() {
    if (prep_job.busy) return;
    {
        std::lock_guard<std::mutex> l(prep_job.mu);
        prep_job.log.clear(); prep_job.error.clear(); prep_job.step.clear(); prep_job.progress = 0;
    }
    prep_job.cancel = 0; prep_job.finished = false; prep_job.busy = true;
    std::string root = stw_game_root();
    std::thread([root] {
        char err[500] = "";
        int rc = stw_prepare_game(root.c_str(),
            [](const char *line, void *) {
                std::lock_guard<std::mutex> l(prep_job.mu);
                prep_job.log.emplace_back(line);
                if (prep_job.log.size() > 4000) prep_job.log.erase(prep_job.log.begin(), prep_job.log.begin() + 1000);
                if (getenv("STW_PREPLOG")) fprintf(stderr, "[prepare] %s\n", line);
            },
            [](int i, int n, const char *title, void *) {
                std::lock_guard<std::mutex> l(prep_job.mu);
                char b[300];
                snprintf(b, sizeof b, "Step %d of %d: %s", i < n ? i + 1 : n, n, title);
                prep_job.step = b;
                prep_job.progress = (double)i / n;
                if (getenv("STW_PREPLOG")) fprintf(stderr, "[prepare] === %s\n", b);
            },
            (volatile int *)&prep_job.cancel, nullptr, err, sizeof err);
        std::lock_guard<std::mutex> l(prep_job.mu);
        prep_job.rc = rc;
        prep_job.error = err;
        prep_job.busy = false;
        prep_job.finished = true;
    }).detach();
}

// A disc image (copied once into <data dir>/game_disc) or an extracted folder (used in place).
void handle_path(const char *path) {
    struct stat st;
    char err[256];
    if (stat(path, &st)) return;
    if (S_ISDIR(st.st_mode)) {
        if (!stw_game_valid(path, err, sizeof err)) { g_message = err; return; }
        use_game_root(path, "");
        return;
    }
    XIso *x = xiso_open(path);
    if (!x) { g_message = "That file is not an Xbox disc image (XDVDFS .iso)."; return; }
    uint32_t n = 0;
    uint8_t *xbe = xiso_read_file(x, "default.xbe", &n);
    if (!xbe) { xiso_close(x); g_message = "That disc image has no default.xbe."; return; }
    int match = stw_bytes_match_build(xbe, n);
    free(xbe);
    if (!match) {
        xiso_close(x);
        g_message = "This disc is not the version this build was made from. To use another version, rebuild with scripts/prepare.sh and that disc.";
        return;
    }
    char dest[1100], tmp[1100];
    stw_path(dest, sizeof dest, "game_disc");
    snprintf(tmp, sizeof tmp, "%s.partial", dest);
    if (stw_game_valid(dest, err, sizeof err)) { xiso_close(x); use_game_root(dest, path); return; }   // copied before: just point at it
    copy_job.cancel = 0; copy_job.finished = false; copy_job.busy = true;
    {
        std::lock_guard<std::mutex> l(copy_job.mu);
        copy_job.status = "Copying the game files from the disc image (about 2 GB, once)...";
        copy_job.progress = 0; copy_job.error.clear();
    }
    std::string iso = path, d = dest, t = tmp;
    std::thread([x, iso, d, t] {
        char e[300] = "";
        int rc = xiso_extract(x, t.c_str(), extract_cb, nullptr, e, sizeof e);
        xiso_close(x);
        if (rc == 0) {
            remove(d.c_str());
            if (rename(t.c_str(), d.c_str())) { rc = -1; snprintf(e, sizeof e, "could not move the copied files into place"); }
        }
        std::lock_guard<std::mutex> l(copy_job.mu);
        copy_job.rc = rc;
        copy_job.error = e;
        copy_job.status = iso + "\n" + d;                      // handed to the UI thread: the image and where its files went
        copy_job.busy = false;
        copy_job.finished = true;
    }).detach();
}

void SDLCALL on_pick(void *, const char *const *files, int) {         // file dialog callback (any thread)
    if (!files || !files[0]) return;
    std::lock_guard<std::mutex> l(g_pick_mu);
    g_picked = files[0];
}

bool game_ready() { char err[256]; return stw_game_valid(stw_game_root(), err, sizeof err) && stw_lifted_ready(); }

void res_text(int idx, int wide, char *out, size_t n) {
    static const int lines[5] = { 480, 720, 1080, 1440, 2160 };
    static const char *names[5] = { "Original", "720p", "1080p", "1440p", "2160p" };
    int h = lines[idx], w = wide ? (h * 16 + 4) / 9 : h * 4 / 3;
    snprintf(out, n, "%s   %d x %d", names[idx], w, h);
}

std::string describe(StwBinding b) {
    if (!b.kind) return "(not set)";
    std::string s;
    if (b.mods & MOD_CTRL) s += "Ctrl + ";
#ifdef __APPLE__
    if (b.mods & MOD_OPT) s += "Option + ";
    if (b.mods & MOD_SHIFT) s += "Shift + ";
    if (b.mods & MOD_CMD) s += "Cmd + ";
#else
    if (b.mods & MOD_OPT) s += "Alt + ";
    if (b.mods & MOD_SHIFT) s += "Shift + ";
    if (b.mods & MOD_CMD) s += "Super + ";
#endif
    if (b.kind == 1) s += stw_key_name(b.code);
    else if (b.code == 0) s += "Left click";
    else if (b.code == 1) s += "Right click";
    else if (b.code == 2) s += "Middle click";
    else { char t[32]; snprintf(t, sizeof t, "Mouse button %d", b.code + 1); s += t; }
    return s;
}

void help(const char *t) { ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); ImGui::TextWrapped("%s", t); ImGui::PopStyleColor(); }

// ---- the launcher's state across frames ----
struct Ui {
    StwSettings c;
    float sens_t = 0;
    int recording_key = -1;          // action waiting for a key press
    int recording_pad = -1;          // Xbox output waiting for a controller input
    Uint64 record_start = 0;
    bool play = false;
};

// A newer release (update.c): a line above the tabs, with its notes and an install button.
static void update_banner(void) {
    StwUpdateInfo i = stw_update_info();
    switch (i.state) {
    case STW_UPD_AVAILABLE: case STW_UPD_MANUAL: {
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.45f, 1), "Phalanx %s is available (you have %s).", i.latest, i.current);
        ImGui::SameLine();
        if (i.state == STW_UPD_AVAILABLE) { char b[64]; snprintf(b, sizeof b, "Update (%.0f MB)", i.size_mb); if (ImGui::SmallButton(b)) stw_update_install(); ImGui::SameLine(); }
        if (ImGui::SmallButton("Release page")) SDL_OpenURL(i.url);
        if (i.state == STW_UPD_MANUAL) ImGui::TextDisabled("%s", i.error);
        if (i.notes[0] && ImGui::TreeNode("What's new")) {
            ImGui::BeginChild("notes", ImVec2(0, 120), ImGuiChildFlags_Borders);
            ImGui::TextWrapped("%s", i.notes);
            ImGui::EndChild();
            ImGui::TreePop();
        }
        ImGui::Separator();
        break;
    }
    case STW_UPD_INSTALLING: ImGui::TextDisabled("Updating to %s: %s", i.latest, i.step); ImGui::Separator(); break;
    case STW_UPD_INSTALLED:
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.45f, 1), "Phalanx %s is installed.", i.latest);
        ImGui::SameLine();
        if (ImGui::SmallButton("Restart now")) stw_update_restart();
        ImGui::TextDisabled("The new version prepares the game again on its first start (a few minutes).");
        ImGui::Separator();
        break;
    case STW_UPD_FAILED:
        if (i.latest[0]) { ImGui::TextColored(ImVec4(0.9f, 0.5f, 0.4f, 1), "Update to %s failed: %s", i.latest, i.error); ImGui::Separator(); }
        break;
    default: break;
    }
}

void tab_game(Ui &u, SDL_Window *win) {
    ImGui::SeparatorText("Game");
    bool copying = copy_job.busy, preparing = prep_job.busy;
    char verr[256];
    bool valid = stw_game_valid(stw_game_root(), verr, sizeof verr);
    if (copying) {
        std::lock_guard<std::mutex> l(copy_job.mu);
        ImGui::TextWrapped("%s", copy_job.status.c_str());
        ImGui::ProgressBar((float)copy_job.progress, ImVec2(-90, 0));
        ImGui::SameLine();
        if (ImGui::Button("Cancel##copy")) copy_job.cancel = 1;
    } else {
        if (valid && stw_lifted_ready()) ImGui::TextColored(ImVec4(0.3f, 0.8f, 0.4f, 1), "Ready: %s", stw_game_root());
        else if (valid) ImGui::TextWrapped("Game found: %s", stw_game_root());
        else ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.45f, 0.35f, 1)), ImGui::TextWrapped("No game found. Choose your Spartan: Total Warrior (Xbox, PAL) disc image (.iso), or a folder extracted from it."), ImGui::PopStyleColor();
        ImGui::BeginDisabled(preparing);
        if (ImGui::Button("Choose disc image...")) {
            static const SDL_DialogFileFilter filters[] = { { "Xbox disc image", "iso;xiso" }, { "All files", "*" } };
            StwSettings cur = stw_settings_get();
            SDL_ShowOpenFileDialog(on_pick, nullptr, win, filters, 2, cur.iso[0] ? cur.iso : nullptr, false);
        }
        ImGui::SameLine();
        if (ImGui::Button("Choose extracted folder...")) SDL_ShowOpenFolderDialog(on_pick, nullptr, win, nullptr, false);
        ImGui::EndDisabled();
    }
    if (preparing || prep_job.finished) {
        std::lock_guard<std::mutex> l(prep_job.mu);
        ImGui::Spacing();
        if (preparing) ImGui::Text("Preparing the game for this computer (about 5 minutes, only once)");
        else if (prep_job.rc) { ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.45f, 0.35f, 1)); ImGui::TextWrapped("Could not prepare the game: %s", prep_job.error.c_str()); ImGui::PopStyleColor(); }
        ImGui::TextUnformatted(prep_job.step.c_str());
        ImGui::ProgressBar((float)prep_job.progress, ImVec2(-90, 0));
        ImGui::SameLine();
        if (preparing) { if (ImGui::Button("Cancel##prep")) prep_job.cancel = 1; }
        else if (prep_job.rc && ImGui::Button("Retry")) { prep_job.finished = false; }
        ImGui::BeginChild("preplog", ImVec2(0, 140), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
        for (auto &line : prep_job.log) ImGui::TextUnformatted(line.c_str());
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 20) ImGui::SetScrollHereY(1.0f);
        ImGui::EndChild();
    }

    ImGui::SeparatorText("Display");
    char cur[64];
    res_text(u.c.scale, u.c.widescreen, cur, sizeof cur);
    if (ImGui::BeginCombo("Resolution", cur)) {
        for (int s = 0; s <= 4; s++) { char t[64]; res_text(s, u.c.widescreen, t, sizeof t); if (ImGui::Selectable(t, u.c.scale == s)) u.c.scale = s; }
        ImGui::EndCombo();
    }
    help("In game: F1 / F2 = lower / higher.");
    const char *aspects[] = { "4:3   original picture", "16:9   widescreen (wider view, HUD kept proportional)" };
    ImGui::Combo("Aspect ratio", &u.c.widescreen, aspects, 2);
    bool full = u.c.fullscreen != 0, show = u.c.show_launcher != 0, coop = u.c.coop != 0;
    if (ImGui::Checkbox("Full screen (F10 in game)", &full)) u.c.fullscreen = full;
    if (ImGui::Checkbox("Two players (experimental)", &coop)) u.c.coop = coop;
    if (ImGui::Checkbox("Show this window at startup (hold Alt while the game starts to bring it back)", &show)) u.c.show_launcher = show;
    bool upd = u.c.check_updates != 0;
    if (ImGui::Checkbox("Check for updates at startup", &upd)) u.c.check_updates = upd;

    ImGui::SeparatorText("Online (experimental)");
    bool online = u.c.online != 0;
    if (ImGui::Checkbox("Play online with a friend through a relay", &online)) u.c.online = online;
    help("Both players pick the same relay and room. The first to join is player 1. The game waits for the other player before it "
         "starts. Run the relay with server/ (docs/ONLINE.md).");
    if (u.c.online) {
        ImGui::InputTextWithHint("Relay", "host:27015", u.c.online_server, sizeof u.c.online_server);
        ImGui::InputTextWithHint("Room", "phalanx", u.c.online_room, sizeof u.c.online_room);
    }

    ImGui::SeparatorText("Mouse look");
    char pct[32];
    snprintf(pct, sizeof pct, "%.0f%%%%", sens_from_slider(u.sens_t) / 0.13333 * 100);
    ImGui::SliderFloat("Camera sensitivity", &u.sens_t, 0, 1, pct);
    u.c.sens = sens_from_slider(u.sens_t);
}

void tab_controls(Ui &u) {
    if (ImGui::Button("Reset all to defaults")) { stw_bindings_reset(); u.recording_key = -1; }
    ImGui::SameLine();
    help("Mouse movement turns the camera and the wheel zooms (not rebindable). Combos: tick a required modifier.");
    if (u.recording_key >= 0) ImGui::TextColored(ImVec4(1, 0.85f, 0.3f, 1), "Press a key for \"%s\" (Esc cancels)...", stw_action_name(u.recording_key));
    if (!ImGui::BeginTable("binds", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY, ImVec2(0, 0))) return;
    ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 0.45f);
    ImGui::TableSetupColumn("Binding", ImGuiTableColumnFlags_WidthStretch, 0.35f);
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 70);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    for (int a = 0; a < STW_NACTIONS; a++) {
        ImGui::PushID(a);
        StwBinding b = stw_binding_get(a);
        ImGui::TableNextRow();
        ImGui::TableNextColumn(); ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(stw_action_name(a));
        ImGui::TableNextColumn(); ImGui::TextUnformatted(u.recording_key == a ? "press a key..." : describe(b).c_str());
        ImGui::TableNextColumn();
        if (ImGui::Button("Edit")) ImGui::OpenPopup("edit");
        if (ImGui::BeginPopup("edit")) {
            if (ImGui::MenuItem("Press a key...")) u.recording_key = a;
            static const char *mb[] = { "Left click", "Right click", "Middle click", "Mouse button 4", "Mouse button 5" };
            for (int i = 0; i < 5; i++) if (ImGui::MenuItem(mb[i])) { b.kind = 2; b.code = i; stw_binding_put(a, b); }
            ImGui::Separator();
#ifdef __APPLE__
            static const char *mn[] = { "Require Shift", "Require Cmd", "Require Ctrl", "Require Option" };
#else
            static const char *mn[] = { "Require Shift", "Require Super", "Require Ctrl", "Require Alt" };
#endif
            for (int i = 0; i < 4; i++) { bool on = (b.mods >> i) & 1; if (ImGui::MenuItem(mn[i], nullptr, on)) { b.mods ^= 1 << i; stw_binding_put(a, b); } }
            ImGui::Separator();
            if (ImGui::MenuItem("Clear")) stw_binding_put(a, StwBinding{ 0, 0, 0 });
            if (ImGui::MenuItem("Default")) stw_binding_put(a, stw_binding_default(a));
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void tab_controller(Ui &u) {
    int n = stw_pad_count();
    if (!n) ImGui::TextWrapped("No controller detected: connect one (USB or Bluetooth) and it appears here. The keyboard and mouse always work.");
    else {
        std::string s = "Detected: ";
        for (int i = 0; i < n; i++) { char t[160]; snprintf(t, sizeof t, "%s%s (port %d)", i ? ", " : "", stw_pad_name(i), i + 1); s += t; }
        s += ". The game uses controller 1.";
        ImGui::TextWrapped("%s", s.c_str());
    }
    StwPadCfg &c = u.c.pad;
    ImGui::PushItemWidth(-ImGui::GetFontSize() * 17);
    bool rumble = c.rumble, iry = c.invert_ry, ily = c.invert_ly, sw = c.swap_face;
    if (ImGui::Checkbox("Rumble", &rumble)) c.rumble = rumble;
    ImGui::SliderFloat("Rumble strength", &c.rumble_strength, 0, 1, "%.2f");
    ImGui::SliderFloat("Left stick dead zone", &c.dz_left, 0, 0.3f, "%.2f");
    ImGui::SliderFloat("Right stick (camera) dead zone", &c.dz_right, 0, 0.3f, "%.2f");
    ImGui::SliderFloat("Camera stick sensitivity", &c.sens_right, 0.5f, 2.0f, "%.2f");
    ImGui::SliderFloat("Trigger counts as a press at", &c.trig_thresh, 0.05f, 0.95f, "%.2f");
    if (ImGui::Checkbox("Invert camera stick vertically", &iry)) c.invert_ry = iry;
    if (ImGui::Checkbox("Invert left stick vertically", &ily)) c.invert_ly = ily;
    if (ImGui::Checkbox("Swap A/B and X/Y (Nintendo-style layout)", &sw)) c.swap_face = sw;
    ImGui::PopItemWidth();
    if (ImGui::Button("Reset controller settings")) { stw_pad_defaults(&c); u.recording_pad = -1; }
    help("Names use Xbox positions: A = bottom button (Cross), B = right (Circle), X = left (Square), Y = top (Triangle).");
    ImGui::SeparatorText("Buttons: the game's button, then the controller input that triggers it");
    if (u.recording_pad >= 0) {
        int s = stw_pad_capture();
        if (s >= 0) { c.map[u.recording_pad] = s; u.recording_pad = -1; }
        else if (SDL_GetTicks() - u.record_start > 8000) u.recording_pad = -1;
    }
    for (int o = 0; o < PO_COUNT; o++) {
        ImGui::PushID(1000 + o);
        const char *cur = u.recording_pad == o ? "press a button..." : c.map[o] < 0 ? "(none)" : stw_pad_src_name(c.map[o]);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(stw_pad_out_name(o));
        ImGui::SameLine(ImGui::GetFontSize() * 10);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
        if (ImGui::BeginCombo("##src", cur)) {
            if (ImGui::Selectable("Press a button...")) { u.recording_pad = o; u.record_start = SDL_GetTicks(); }
            if (ImGui::Selectable("None", c.map[o] < 0)) c.map[o] = -1;
            ImGui::Separator();
            for (int s = 0; s < PS_COUNT; s++) if (ImGui::Selectable(stw_pad_src_name(s), c.map[o] == s)) c.map[o] = s;
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }
}

void tab_quality(Ui &u) {
    const char *aa[] = { "Off", "FXAA (post filter, cheap)", "MSAA 2x (3D scene)", "MSAA 4x (3D scene)" };
    ImGui::Combo("Anti-aliasing", &u.c.aa, aa, 4);
    help("FXAA smooths every edge of the final image; MSAA smooths the 3D geometry (costs GPU time).");
    char lbl[16];
    if (u.c.sharpen) snprintf(lbl, sizeof lbl, "%d%%%%", u.c.sharpen); else snprintf(lbl, sizeof lbl, "off");
    ImGui::SliderInt("Sharpening", &u.c.sharpen, 0, 100, lbl);
    help("Contrast-adaptive sharpening of the final image (off = 0).");
    bool bloom = u.c.bloom_hq;
    if (ImGui::Checkbox("Smooth bloom at high internal resolution", &bloom)) u.c.bloom_hq = bloom;
    help("Anti-aliasing and bloom options apply at the next start of the game.");
}

}  // namespace

extern "C" void stw_launcher_run(SDL_Window *win, SDL_GPUDevice *dev) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui::StyleColorsDark();
    float scale = SDL_GetWindowDisplayScale(win);
    if (scale <= 0) scale = 1;
    ImGui::GetStyle().ScaleAllSizes(scale);
    io.FontGlobalScale = scale;
    ImGui_ImplSDL3_InitForSDLGPU(win);
    ImGui_ImplSDLGPU3_InitInfo ii;
    ii.Device = dev;
    ii.ColorTargetFormat = SDL_GetGPUSwapchainTextureFormat(dev, win);
    ImGui_ImplSDLGPU3_Init(&ii);
    SDL_SetWindowTitle(win, "Phalanx - launcher");
    SDL_SetWindowSize(win, (int)(640 * scale), (int)(720 * scale));
    SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    SDL_ShowWindow(win);

    Ui u;
    u.c = stw_settings_get();
    if (getenv("STW_RES")) { int v = atoi(getenv("STW_RES")); if (v >= 0 && v <= 4) u.c.scale = v; }
    u.sens_t = (float)slider_from_sens(u.c.sens);
    if (getenv("STW_LAUNCHERPICK")) handle_path(getenv("STW_LAUNCHERPICK"));     // debug: feed a path to the same code the file dialogs use
    stw_update_check();                                       // a newer release? (in the background; update.c)
    while (!u.play) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (u.recording_key >= 0 && e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) {   // binding capture: the key and the modifiers held with it
                int a = u.recording_key;
                u.recording_key = -1;
                if (e.key.scancode != SDL_SCANCODE_ESCAPE) {
                    StwBinding nb = { 1, (int)e.key.scancode, 0 };
                    bool is_mod = e.key.scancode >= SDL_SCANCODE_LCTRL && e.key.scancode <= SDL_SCANCODE_RGUI;   // a modifier key on its own
                    if (!is_mod) nb.mods = ((e.key.mod & SDL_KMOD_SHIFT) ? MOD_SHIFT : 0) | ((e.key.mod & SDL_KMOD_GUI) ? MOD_CMD : 0) |
                                           ((e.key.mod & SDL_KMOD_CTRL) ? MOD_CTRL : 0) | ((e.key.mod & SDL_KMOD_ALT) ? MOD_OPT : 0);
                    stw_binding_put(a, nb);
                }
                continue;
            }
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) { fflush(NULL); _exit(0); }
            if (e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMOVED) stw_pad_event(&e);
        }
        if (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) { SDL_Delay(10); continue; }
        {   // results handed over by the dialogs and the background jobs
            std::string pick;
            { std::lock_guard<std::mutex> l(g_pick_mu); pick.swap(g_picked); }
            if (!pick.empty() && !copy_job.busy && !prep_job.busy) handle_path(pick.c_str());
            if (copy_job.finished) {
                copy_job.finished = false;
                std::lock_guard<std::mutex> l(copy_job.mu);
                if (copy_job.rc == 0) {
                    size_t nl = copy_job.status.find('\n');
                    use_game_root(copy_job.status.substr(nl + 1).c_str(), copy_job.status.substr(0, nl).c_str());
                } else if (!copy_job.cancel) g_message = "Could not copy the game files: " + copy_job.error;
            }
            char verr[256];
            if (!copy_job.busy && !prep_job.busy && !prep_job.finished && stw_game_valid(stw_game_root(), verr, sizeof verr) && !stw_lifted_ready())
                start_prepare();                                           // this disc has to be translated for this computer first
            if (prep_job.finished && prep_job.rc == 0) prep_job.finished = false;
        }
        if (getenv("STW_LAUNCHERAUTOPLAY") && game_ready()) u.play = true;

        ImGui_ImplSDLGPU3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        const ImGuiViewport *vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
        update_banner();
        ImGui::BeginChild("tabs", ImVec2(0, -footer));
        if (ImGui::BeginTabBar("tabs")) {
            if (ImGui::BeginTabItem("Game and display")) { tab_game(u, win); ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Controls")) { tab_controls(u); ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Controller")) { tab_controller(u); ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Quality")) { tab_quality(u); ImGui::EndTabItem(); }
            ImGui::EndTabBar();
        }
        ImGui::EndChild();
        ImGui::Separator();
        if (ImGui::Button("Quit", ImVec2(90 * scale, 0))) { fflush(NULL); _exit(0); }
        ImGui::SameLine(ImGui::GetWindowWidth() - 100 * scale);
        bool ready = game_ready() && !copy_job.busy && !prep_job.busy;
        ImGui::BeginDisabled(!ready);
        if (ImGui::Button("Play", ImVec2(90 * scale, 0)) || (ready && ImGui::IsKeyPressed(ImGuiKey_Enter) && u.recording_key < 0)) u.play = true;
        ImGui::EndDisabled();
        if (!g_message.empty()) ImGui::OpenPopup("message");
        if (ImGui::BeginPopupModal("message", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::PushTextWrapPos(420 * scale);
            ImGui::TextUnformatted(g_message.c_str());
            ImGui::PopTextWrapPos();
            if (ImGui::Button("OK")) { g_message.clear(); ImGui::CloseCurrentPopup(); }
            ImGui::EndPopup();
        }
        ImGui::End();
        ImGui::Render();

        // settings edited on the tabs are saved as they change (bindings are saved by stw_binding_put)
        StwSettings now = stw_settings_get();
        StwSettings want = u.c;
        memcpy(want.game_root, now.game_root, sizeof want.game_root);
        memcpy(want.iso, now.iso, sizeof want.iso);
        if (memcmp(&now, &want, sizeof now)) { stw_settings_put(&want); u.c = stw_settings_get(); }

        ImDrawData *dd = ImGui::GetDrawData();
        SDL_GPUCommandBuffer *cb = SDL_AcquireGPUCommandBuffer(dev);
        SDL_GPUTexture *sw = nullptr;
        if (SDL_WaitAndAcquireGPUSwapchainTexture(cb, win, &sw, nullptr, nullptr) && sw) {
            ImGui_ImplSDLGPU3_PrepareDrawData(dd, cb);
            SDL_GPUColorTargetInfo ct = {};
            ct.texture = sw; ct.load_op = SDL_GPU_LOADOP_CLEAR; ct.store_op = SDL_GPU_STOREOP_STORE;
            ct.clear_color = { 0.08f, 0.08f, 0.09f, 1 };
            SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cb, &ct, 1, nullptr);
            ImGui_ImplSDLGPU3_RenderDrawData(dd, cb, rp);
            SDL_EndGPURenderPass(rp);
        }
        SDL_SubmitGPUCommandBuffer(cb);
    }
    SDL_WaitForGPUIdle(dev);
    ImGui_ImplSDLGPU3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_SetWindowTitle(win, "Phalanx: Spartan: Total Warrior");
}

// ---- In-game notice: a short message over one view of the game window (co-op: "connect controller 2") ----
// Its own ImGui context, with no platform backend and no input: the launcher's context is gone by the time the game runs.
static ImGuiContext *notice_ctx;
extern "C" void stw_notice_draw(SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cb, SDL_GPUTexture *target, SDL_GPUTextureFormat fmt,
                                unsigned w, unsigned h, float x, float y, float aw, float ah, const char *text) {
    ImGuiContext *was = ImGui::GetCurrentContext();
    if (!notice_ctx) {
        notice_ctx = ImGui::CreateContext();
        ImGui::SetCurrentContext(notice_ctx);
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::StyleColorsDark();
        ImGui_ImplSDLGPU3_InitInfo ii;
        ii.Device = dev;
        ii.ColorTargetFormat = fmt;
        ImGui_ImplSDLGPU3_Init(&ii);
    }
    ImGui::SetCurrentContext(notice_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)w, (float)h);
    io.DeltaTime = 1.0f / 60;
    float scale = ah / 260.0f;                               // about a 26th of the view's height for a line of text
    if (scale < 1) scale = 1;
    ImGui_ImplSDLGPU3_NewFrame();
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(x + aw / 2, y + ah / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.8f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14 * scale, 10 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6 * scale);
    ImGui::Begin("notice", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImGui::SetWindowFontScale(scale);
    ImGui::TextUnformatted(text);
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::Render();
    ImDrawData *dd = ImGui::GetDrawData();
    ImGui_ImplSDLGPU3_PrepareDrawData(dd, cb);
    SDL_GPUColorTargetInfo ct = {};
    ct.texture = target; ct.load_op = SDL_GPU_LOADOP_LOAD; ct.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cb, &ct, 1, nullptr);
    ImGui_ImplSDLGPU3_RenderDrawData(dd, cb, rp);
    SDL_EndGPURenderPass(rp);
    ImGui::SetCurrentContext(was);
}
