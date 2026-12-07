// frlsound.cpp - FR Legends car sound swapper + in-game menu. il2cpp, arm64-v8a, GLES3.
// hooks UnityEngine.AudioSource Play / PlayOneShot / set_clip, swaps AudioClip by NAME -> wav/mp3/ogg from folder.
// pitch/rpm stays under game control (AudioSource.pitch untouched), only the sample changes.
// menu: ImGui drawn from an eglSwapBuffers hook; touch read from Input.touchCount/GetTouch (legacy Input).
// regen: nothing to dump, everything resolves by name at runtime (needs libil2cpp.so exports intact).
#include <EGL/egl.h>
#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "dobby.h"
#include "imgui.h"
#include "imgui_impl_opengl3.h"
#define DR_MP3_IMPLEMENTATION
#include "dr_mp3.h"
extern "C" int stb_vorbis_decode_filename(const char* filename, int* channels, int* sample_rate, short** output);

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "frlsound", __VA_ARGS__)

// ---- il2cpp api (resolved via dlsym) ----
static void* (*il2cpp_domain_get)();
static void* (*il2cpp_thread_attach)(void*);
static void* (*il2cpp_domain_assembly_open)(void*, const char*);
static void* (*il2cpp_assembly_get_image)(void*);
static void* (*il2cpp_class_from_name)(void*, const char*, const char*);
static void* (*il2cpp_class_get_method_from_name)(void*, const char*, int);
static void* (*il2cpp_runtime_invoke)(void*, void*, void**, void**);
static void* (*il2cpp_string_new)(const char*);
static void* (*il2cpp_array_new)(void*, uintptr_t);
static void* (*il2cpp_get_corlib)();
static uint32_t (*il2cpp_gchandle_new)(void*, bool);

static std::string gDir;
static std::mutex gMx;                                            // guards gSeen*, gRules, gClips
static std::set<std::string> gSeen;
static std::vector<std::string> gSeenList;                        // first-seen order, shown in menu
static std::vector<std::pair<std::string, std::string>> gRules;   // lower(clip name substr) -> audio file
static std::map<std::string, void*> gClips;                       // file -> AudioClip (null = failed)
static time_t gCfgM = 0, gLastPoll = 0;

static void *mClipCreate, *mClipSetData, *mSingleCls;
static void *miGetClip, *miGetName, *miSetClip;
static void *pGetClip, *pGetName;

static void logFile(const std::string& s) {
    std::ofstream f(gDir + "/log.txt", std::ios::app);
    f << s << "\n";
    LOGI("%s", s.c_str());
}
static std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
static bool endsWith(const std::string& l, const char* x) {
    size_t n = strlen(x);
    return l.size() > n && l.compare(l.size() - n, n, x) == 0;
}
static void* mp(void* mi) { return mi ? *(void**)mi : nullptr; }   // MethodInfo->methodPointer (first field)

// Object.get_name -> utf8 (ascii fold). Il2CppString: len @0x10, utf16 chars @0x14
static std::string nameOf(void* obj) {
    if (!obj || !pGetName) return "";
    void* s = ((void* (*)(void*, void*))pGetName)(obj, miGetName);
    if (!s) return "";
    int32_t len = *(int32_t*)((char*)s + 0x10);
    const char16_t* c = (const char16_t*)((char*)s + 0x14);
    std::string o;
    for (int i = 0; i < len && i < 256; i++) o += c[i] < 128 ? (char)c[i] : '?';
    return o;
}

// ---- config: map.ini  ->  clipNameSubstring=file ----
static void loadCfg() {
    std::ifstream f(gDir + "/map.ini");
    std::string line;
    gRules.clear();
    gClips.clear();
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t e = line.find('=');
        if (e == std::string::npos) continue;
        std::string k = lower(trim(line.substr(0, e))), v = trim(line.substr(e + 1));
        if (!k.empty() && !v.empty()) gRules.push_back({k, v});
    }
    logFile("config loaded, rules=" + std::to_string(gRules.size()));
}
static void saveCfg() {   // call with gMx held
    {
        std::ofstream f(gDir + "/map.ini");
        f << "# clipNameSubstring=file   (wav/mp3/ogg in this folder; edited by the in-game menu too)\n";
        for (auto& r : gRules) f << r.first << "=" << r.second << "\n";
    }
    struct stat st;
    if (!stat((gDir + "/map.ini").c_str(), &st)) gCfgM = st.st_mtime;   // don't re-load our own write
}
static void pollCfg() {
    time_t now = time(nullptr);
    if (now == gLastPoll) return;
    gLastPoll = now;
    struct stat st;
    if (stat((gDir + "/map.ini").c_str(), &st)) return;
    if (st.st_mtime != gCfgM) { gCfgM = st.st_mtime; loadCfg(); }
}
static std::string ruleFor(const std::string& clipName) {   // call with gMx held
    std::string k = lower(clipName);
    for (auto& r : gRules) if (r.first == k) return r.second;
    return "";
}
static void setRule(const std::string& clipName, const std::string& file) {   // call with gMx held; "" = remove
    std::string k = lower(clipName);
    gRules.erase(std::remove_if(gRules.begin(), gRules.end(), [&](auto& r) { return r.first == k; }), gRules.end());
    if (!file.empty()) gRules.push_back({k, file});
    saveCfg();
}

// ---- audio decode: wav (PCM16) / mp3 (dr_mp3) / ogg (stb_vorbis) ----
struct Wav { int ch = 0, rate = 0; std::vector<float> data; };
static bool loadWav(const std::string& p, Wav& w) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (b.size() < 44 || memcmp(b.data(), "RIFF", 4) || memcmp(b.data() + 8, "WAVE", 4)) return false;
    size_t pos = 12; uint16_t fmt = 0, bits = 0;
    while (pos + 8 <= b.size()) {
        uint32_t sz; memcpy(&sz, &b[pos + 4], 4);
        if (!memcmp(&b[pos], "fmt ", 4) && pos + 24 <= b.size()) {
            uint16_t c; uint32_t r;
            memcpy(&fmt, &b[pos + 8], 2); memcpy(&c, &b[pos + 10], 2);
            memcpy(&r, &b[pos + 12], 4);  memcpy(&bits, &b[pos + 22], 2);
            w.ch = c; w.rate = (int)r;
        } else if (!memcmp(&b[pos], "data", 4)) {
            if (fmt != 1 || bits != 16 || w.ch <= 0 || w.rate <= 0) return false;
            size_t n = std::min<size_t>(sz, b.size() - pos - 8) / 2;
            n = (n / w.ch) * w.ch;
            w.data.resize(n);
            for (size_t i = 0; i < n; i++) { int16_t s; memcpy(&s, &b[pos + 8 + i * 2], 2); w.data[i] = s / 32768.f; }
            return n > 0;
        }
        pos += 8 + sz + (sz & 1);
    }
    return false;
}
static bool loadAudio(const std::string& path, Wav& w) {
    std::string l = lower(path);
    if (endsWith(l, ".mp3")) {
        drmp3_config c; drmp3_uint64 frames = 0;
        float* pcm = drmp3_open_file_and_read_pcm_frames_f32(path.c_str(), &c, &frames, nullptr);
        if (!pcm || !frames) return false;
        w.ch = (int)c.channels; w.rate = (int)c.sampleRate;
        w.data.assign(pcm, pcm + frames * c.channels);
        drmp3_free(pcm, nullptr);
        return w.ch > 0 && w.rate > 0;
    }
    if (endsWith(l, ".ogg")) {
        int ch = 0, rate = 0; short* s = nullptr;
        int n = stb_vorbis_decode_filename(path.c_str(), &ch, &rate, &s);   // n = samples per channel
        if (n <= 0 || !s) return false;
        w.ch = ch; w.rate = rate;
        w.data.resize((size_t)n * ch);
        for (size_t i = 0; i < w.data.size(); i++) w.data[i] = s[i] / 32768.f;
        free(s);
        return true;
    }
    return loadWav(path, w);
}

// must run on a game thread (hooks do). AudioClip.Create(name,len,ch,freq,stream) + SetData(float[],0)
static void* getClip(const std::string& file) {
    auto it = gClips.find(file);
    if (it != gClips.end()) return it->second;
    void* clip = nullptr;
    Wav w;
    if (!loadAudio(gDir + "/" + file, w)) {
        logFile("audio load failed (wav must be PCM 16-bit): " + file);
    } else {
        int len = (int)(w.data.size() / w.ch), ch = w.ch, rate = w.rate; bool stream = false;
        void* a[5] = { il2cpp_string_new(("frlsound:" + file).c_str()), &len, &ch, &rate, &stream };
        void* ex = nullptr;
        clip = il2cpp_runtime_invoke(mClipCreate, nullptr, a, &ex);
        if (ex || !clip) { clip = nullptr; logFile("AudioClip.Create threw: " + file); }
        else {
            void* arr = il2cpp_array_new(mSingleCls, w.data.size());
            memcpy((char*)arr + 0x20, w.data.data(), w.data.size() * sizeof(float));   // arm64 Il2CppArray data offset
            int off = 0; void* b[2] = { arr, &off };
            il2cpp_runtime_invoke(mClipSetData, clip, b, &ex);
            if (ex) { clip = nullptr; logFile("AudioClip.SetData threw: " + file); }
            else { il2cpp_gchandle_new(clip, true); logFile("clip ready: " + file); }
        }
    }
    gClips[file] = clip;
    return clip;
}

static void* maybeSwap(void* clip) {
    if (!clip) return clip;
    std::lock_guard<std::mutex> g(gMx);
    pollCfg();
    std::string n = nameOf(clip);
    if (n.rfind("frlsound:", 0) == 0) return clip;
    if (gSeen.insert(n).second) { gSeenList.push_back(n); logFile("clip seen: " + n); }
    std::string ln = lower(n);
    for (auto& r : gRules)
        if (ln.find(r.first) != std::string::npos) { void* c = getClip(r.second); return c ? c : clip; }
    return clip;
}

// ---- audio hooks ----
static void (*o_set_clip)(void*, void*, void*);
static void (*o_play0)(void*, void*);
static void (*o_play1)(void*, uint64_t, void*);
static void (*o_shot2)(void*, void*, float, void*);
static void (*o_shot1)(void*, void*, void*);

static void swapOn(void* self) {   // Play() with clip assigned in prefab: swap before it starts
    void* c = ((void* (*)(void*, void*))pGetClip)(self, miGetClip);
    void* n = maybeSwap(c);
    if (n != c && o_set_clip) o_set_clip(self, n, miSetClip);
}
static void h_set_clip(void* s, void* c, void* mi) { o_set_clip(s, maybeSwap(c), mi); }
static void h_play0(void* s, void* mi) { swapOn(s); o_play0(s, mi); }
static void h_play1(void* s, uint64_t d, void* mi) { swapOn(s); o_play1(s, d, mi); }
static void h_shot2(void* s, void* c, float v, void* mi) { o_shot2(s, maybeSwap(c), v, mi); }
static void h_shot1(void* s, void* c, void* mi) { o_shot1(s, maybeSwap(c), mi); }

static bool hook(void* cls, const char* name, int argc, void* repl, void** orig) {
    void* mi = il2cpp_class_get_method_from_name(cls, name, argc);
    void* p = mp(mi);
    if (!p) { logFile(std::string("method not found: ") + name + "/" + std::to_string(argc)); return false; }
    if (!strcmp(name, "set_clip")) miSetClip = mi;
    DobbyHook(p, (dobby_dummy_func_t)repl, (dobby_dummy_func_t*)orig);
    logFile(std::string("hooked ") + name + "/" + std::to_string(argc));
    return true;
}

// ---- touch: game thread -> render thread ----
// UnityEngine.Touch layout (legacy Input), returned by value (>16 bytes -> hidden pointer, same as C++)
struct Touch { int id; float px, py, rx, ry, dx, dy, dt; int tap, phase, type; float pr, mpr, rad, radv, alt, az; };
struct Ev { float x, y; bool down; };   // x,y = Unity screen px (origin bottom-left)

static int (*o_count)(void*);
static void *pGetTouch, *miGetTouch;
static std::mutex gEvMx;
static std::vector<Ev> gEv;
static std::atomic<int> gH{0};
static std::atomic<float> gR[2][4];     // menu rects (imgui coords, top-left origin): button, window
static bool gTracking = false, gMine = false, gEndedMine = false;
static float gLx = 0, gLy = 0;

static void pushEv(float x, float y, bool d) {
    std::lock_guard<std::mutex> g(gEvMx);
    if (!gEv.empty() && gEv.back().x == x && gEv.back().y == y && gEv.back().down == d) return;
    if (gEv.size() > 128) gEv.erase(gEv.begin());
    gEv.push_back({x, y, d});
}
static bool inRects(float x, float y) {
    for (auto& r : gR) {
        float rx = r[0].load(), ry = r[1].load(), rw = r[2].load(), rh = r[3].load();
        if (rw > 0 && rh > 0 && x >= rx && x <= rx + rw && y >= ry && y <= ry + rh) return true;
    }
    return false;
}
// get_touchCount runs on the game thread every frame (uGUI polls it). a touch that BEGINS on the menu is
// fed to imgui and hidden from the game (count -> 0) for its whole lifetime.
static int h_count(void* mi) {
    int n = o_count(mi);
    if (!pGetTouch) return n;
    bool mine = gMine || gEndedMine;
    if (n <= 0) {
        if (gMine) { pushEv(gLx, gLy, false); gMine = false; }
        gTracking = false; gEndedMine = false;
        return n;
    }
    Touch t = ((Touch (*)(int, void*))pGetTouch)(0, miGetTouch);
    float H = (float)gH.load();
    if (!gTracking) {
        if (t.phase < 3) {
            gTracking = true; gEndedMine = false;
            gMine = H > 0 && inRects(t.px, H - t.py);
            if (gMine) { gLx = t.px; gLy = t.py; pushEv(t.px, t.py, true); }
            mine = gMine;
        }
    } else if (gMine) {
        gLx = t.px; gLy = t.py;
        bool up = t.phase >= 3;
        pushEv(t.px, t.py, !up);
        if (up) { gMine = false; gEndedMine = true; }
    }
    if (t.phase >= 3) gTracking = false;
    return (mine && n == 1) ? 0 : n;
}

// ---- menu (render thread) ----
static bool gOpen = false;
static int gSel = -1;
static std::vector<std::string> gFiles;

static void rescanFiles() {
    gFiles.clear();
    if (DIR* d = opendir(gDir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name, l = lower(n);
            if (endsWith(l, ".wav") || endsWith(l, ".mp3") || endsWith(l, ".ogg")) gFiles.push_back(n);
        }
        closedir(d);
    }
    std::sort(gFiles.begin(), gFiles.end());
}
static void storeRect(int i, bool visible) {
    ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    gR[i][0] = p.x; gR[i][1] = p.y; gR[i][2] = visible ? s.x : 0.f; gR[i][3] = visible ? s.y : 0.f;
}
static void tabSound() {
    std::unique_lock<std::mutex> lk(gMx, std::try_to_lock);   // game thread may be decoding a song: don't stall render
    if (!lk.owns_lock()) { ImGui::Text("loading..."); return; }
    ImGui::TextWrapped("1. start the car engine, tap the clip that appears");
    if (ImGui::Button("Clear list")) { gSeen.clear(); gSeenList.clear(); gSel = -1; }
    float avail = ImGui::GetContentRegionAvail().y;
    ImGui::BeginChild("clips", ImVec2(0, avail * 0.42f), ImGuiChildFlags_Borders);
    for (int i = 0; i < (int)gSeenList.size(); i++) {
        std::string r = ruleFor(gSeenList[i]);
        std::string label = gSeenList[i] + (r.empty() ? "" : "  ->  " + r) + "##c" + std::to_string(i);
        if (ImGui::Selectable(label.c_str(), gSel == i)) gSel = i;
    }
    ImGui::EndChild();
    ImGui::TextWrapped("2. tap a sound (applies on next engine start / respawn)");
    ImGui::BeginChild("files", ImVec2(0, 0), ImGuiChildFlags_Borders);
    bool have = gSel >= 0 && gSel < (int)gSeenList.size();
    std::string cur = have ? ruleFor(gSeenList[gSel]) : "";
    if (ImGui::Selectable("<original game sound>", have && cur.empty()) && have) setRule(gSeenList[gSel], "");
    for (int i = 0; i < (int)gFiles.size(); i++) {
        std::string label = gFiles[i] + "##f" + std::to_string(i);
        if (ImGui::Selectable(label.c_str(), have && cur == gFiles[i]) && have) setRule(gSeenList[gSel], gFiles[i]);
    }
    ImGui::EndChild();
}
static void tabConfig() {
    std::unique_lock<std::mutex> lk(gMx, std::try_to_lock);
    if (!lk.owns_lock()) { ImGui::Text("loading..."); return; }
    if (ImGui::Button("Rescan sound files")) rescanFiles();
    if (ImGui::Button("Reset all to original")) { gRules.clear(); saveCfg(); }
    ImGui::Text("files: %d   rules: %d", (int)gFiles.size(), (int)gRules.size());
    ImGui::TextWrapped("add songs (wav pcm16 / mp3 / ogg) to:");
    ImGui::TextWrapped("%s", gDir.c_str());
}
static void buildUi(int w, int h) {
    ImGui::SetNextWindowPos(ImVec2(w * 0.02f, h * 0.02f), ImGuiCond_FirstUseEver);
    ImGui::Begin("##frlbtn", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize |
                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings);
    if (ImGui::Button(gOpen ? "FRL x" : "FRL")) { gOpen = !gOpen; if (gOpen) rescanFiles(); }
    float by = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
    storeRect(0, true);
    ImGui::End();
    if (!gOpen) { gR[1][2] = 0.f; gR[1][3] = 0.f; return; }
    ImGui::SetNextWindowPos(ImVec2(w * 0.02f, by + 8.f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(w * 0.62f, h * 0.72f), ImGuiCond_FirstUseEver);
    ImGui::Begin("FRL Sound", &gOpen, ImGuiWindowFlags_NoSavedSettings);
    if (ImGui::BeginTabBar("tabs")) {
        if (ImGui::BeginTabItem("SOUND")) { tabSound(); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("CONFIG")) { tabConfig(); ImGui::EndTabItem(); }
        ImGui::EndTabBar();
    }
    storeRect(1, true);
    ImGui::End();
}

static EGLBoolean (*o_swap)(EGLDisplay, EGLSurface);
static EGLBoolean h_swap(EGLDisplay d, EGLSurface s) {
    static bool init = false;
    static float lastScale = 0;
    static bool lastDown = false;
    static auto last = std::chrono::steady_clock::now();
    EGLint w = 0, h = 0;
    eglQuerySurface(d, s, EGL_WIDTH, &w);
    eglQuerySurface(d, s, EGL_HEIGHT, &h);
    if (w > 0 && h > 0 && eglGetCurrentContext() != EGL_NO_CONTEXT) {
        if (!init) {
            IMGUI_CHECKVERSION();
            ImGui::CreateContext();
            ImGuiIO& io0 = ImGui::GetIO();
            io0.IniFilename = nullptr;
            io0.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
            ImGui_ImplOpenGL3_Init("#version 300 es");
            rescanFiles();
            init = true;
            logFile("menu ready");
        }
        ImGuiIO& io = ImGui::GetIO();
        gH = h;
        io.DisplaySize = ImVec2((float)w, (float)h);
        auto now = std::chrono::steady_clock::now();
        io.DeltaTime = std::max(std::chrono::duration<float>(now - last).count(), 0.001f);
        last = now;
        float sc = std::min(std::max(std::min(w, h) / 400.f, 1.5f), 4.f);   // phone-sized widgets
        if (sc != lastScale) {
            lastScale = sc;
            ImGui::GetStyle() = ImGuiStyle();
            ImGui::StyleColorsDark();
            ImGui::GetStyle().ScaleAllSizes(sc);
            io.FontGlobalScale = sc;
        }
        std::vector<Ev> evs;
        { std::lock_guard<std::mutex> g(gEvMx); evs.swap(gEv); }
        for (auto& e : evs) {
            io.AddMousePosEvent(e.x, (float)h - e.y);   // unity origin bottom-left -> imgui top-left
            io.AddMouseButtonEvent(0, e.down);
            lastDown = e.down;
        }
        if (!evs.empty() && !lastDown) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);   // finger lifted: no hover
        ImGui_ImplOpenGL3_NewFrame();
        ImGui::NewFrame();
        buildUi(w, h);
        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    }
    return o_swap(d, s);
}

static void* initThread(void*) {
    char buf[256] = {0};
    if (FILE* f = fopen("/proc/self/cmdline", "r")) { fread(buf, 1, 255, f); fclose(f); }
    std::string pkg = buf;
    std::string base = "/storage/emulated/0/Android/data/" + pkg + "/files";
    gDir = base + "/frlsound";
    mkdir(base.c_str(), 0771); mkdir(gDir.c_str(), 0771);
    if (access((gDir + "/map.ini").c_str(), F_OK)) {
        std::ofstream f(gDir + "/map.ini");
        f << "# clipNameSubstring=file   (wav/mp3/ogg in this folder; edited by the in-game menu too)\n";
    }

    void* h = nullptr;
    while (!(h = dlopen("libil2cpp.so", RTLD_NOLOAD | RTLD_NOW))) sleep(1);
#define R(n) n = (decltype(n))dlsym(h, #n); if (!n) { logFile("il2cpp export missing: " #n " (stripped? need il2cpp dump)"); return nullptr; }
    R(il2cpp_domain_get) R(il2cpp_thread_attach) R(il2cpp_domain_assembly_open) R(il2cpp_assembly_get_image)
    R(il2cpp_class_from_name) R(il2cpp_class_get_method_from_name) R(il2cpp_runtime_invoke)
    R(il2cpp_string_new) R(il2cpp_array_new) R(il2cpp_get_corlib) R(il2cpp_gchandle_new)
#undef R

    void* dom = nullptr;
    while (!(dom = il2cpp_domain_get())) sleep(1);
    il2cpp_thread_attach(dom);

    auto image = [&](const char* asmName, int tries) -> void* {
        for (int i = 0; i < tries; i++) {
            if (void* a = il2cpp_domain_assembly_open(dom, asmName)) return il2cpp_assembly_get_image(a);
            sleep(1);
        }
        return nullptr;
    };
    void* audio = image("UnityEngine.AudioModule", 120);
    void* core = image("UnityEngine.CoreModule", 120);
    if (!audio || !core) { logFile("unity module assemblies not found"); return nullptr; }

    void* cSrc  = il2cpp_class_from_name(audio, "UnityEngine", "AudioSource");
    void* cClip = il2cpp_class_from_name(audio, "UnityEngine", "AudioClip");
    void* cObj  = il2cpp_class_from_name(core,  "UnityEngine", "Object");
    mSingleCls  = il2cpp_class_from_name(il2cpp_get_corlib(), "System", "Single");
    if (!cSrc || !cClip || !cObj || !mSingleCls) { logFile("class resolve failed"); return nullptr; }

    mClipCreate  = il2cpp_class_get_method_from_name(cClip, "Create", 5);
    mClipSetData = il2cpp_class_get_method_from_name(cClip, "SetData", 2);
    miGetClip = il2cpp_class_get_method_from_name(cSrc, "get_clip", 0);
    miGetName = il2cpp_class_get_method_from_name(cObj, "get_name", 0);
    pGetClip = mp(miGetClip); pGetName = mp(miGetName);
    if (!mClipCreate || !mClipSetData || !pGetClip || !pGetName) { logFile("helper methods missing"); return nullptr; }

    hook(cSrc, "set_clip", 1, (void*)h_set_clip, (void**)&o_set_clip);
    hook(cSrc, "Play", 0, (void*)h_play0, (void**)&o_play0);
    hook(cSrc, "Play", 1, (void*)h_play1, (void**)&o_play1);
    hook(cSrc, "PlayOneShot", 2, (void*)h_shot2, (void**)&o_shot2);
    hook(cSrc, "PlayOneShot", 1, (void*)h_shot1, (void**)&o_shot1);

    // touch for the menu: Input lives in InputLegacyModule (unity 2019.2+), older builds in CoreModule
    void* cInput = nullptr;
    if (void* inp = image("UnityEngine.InputLegacyModule", 3)) cInput = il2cpp_class_from_name(inp, "UnityEngine", "Input");
    if (!cInput) cInput = il2cpp_class_from_name(core, "UnityEngine", "Input");
    if (cInput) {
        miGetTouch = il2cpp_class_get_method_from_name(cInput, "GetTouch", 1);
        pGetTouch = mp(miGetTouch);
        if (pGetTouch) hook(cInput, "get_touchCount", 0, (void*)h_count, (void**)&o_count);
    }
    if (!pGetTouch || !o_count) { pGetTouch = nullptr; logFile("touch hook failed: menu can't get input (game not using legacy Input?)"); }

    if (void* egl = dlopen("libEGL.so", RTLD_NOW))
        if (void* p = dlsym(egl, "eglSwapBuffers")) {
            DobbyHook(p, (dobby_dummy_func_t)h_swap, (dobby_dummy_func_t*)&o_swap);
            logFile("hooked eglSwapBuffers");
        }
    logFile("ready");
    return nullptr;
}

__attribute__((constructor)) static void onLoad() {
    pthread_t t;
    pthread_create(&t, nullptr, initThread, nullptr);
    pthread_detach(t);
}
