// Virtual memory card: emulates an 8 MB card in slot 1, with saves stored as normal
// files in a folder on the PC (default: "memcard" next to where the game is started).
// Slot 2 is reported as empty. Implements the libmc API used by the game.
#include "runtime.h"
#include <filesystem>
#include <vector>
#include <string>
#include <ctime>
namespace fs = std::filesystem;

#define ARG(n) ((u32)c->r[4 + (n)].ud[0])
#define RET(v) (c->r[2].ud[0] = S32((u32)(v)))
#define HLE(name) void hle_##name(Ctx* c)

static std::string guest_str(u32 a) {
    std::string s;
    for (int i = 0; i < 1024; i++) { char ch = (char)rd8(a + i); if (!ch) break; s += ch; }
    return s;
}

// libmc command ids reported by sceMcSync
enum { MC_GETINFO = 0x01, MC_OPEN = 0x02, MC_CLOSE = 0x03, MC_SEEK = 0x04, MC_READ = 0x05, MC_WRITE = 0x06,
       MC_FLUSH = 0x0A, MC_MKDIR = 0x0B, MC_CHDIR = 0x0C, MC_GETDIR = 0x0D, MC_SETINFO = 0x0E, MC_DELETE = 0x0F,
       MC_FORMAT = 0x10, MC_UNFORMAT = 0x11, MC_GETENTSPACE = 0x12, MC_RENAME = 0x13 };

static int g_cmd = 0;          // last command
static s32 g_result = 0;       // its result
static bool g_pending = false;
static bool g_first_info = true;
static std::string g_cwd = "/";

static void done(int cmd, s32 result) {
    g_cmd = cmd; g_result = result; g_pending = true;
    if (g_cfg.trace_hle) LOG("memcard: cmd %02X -> result %d", cmd, result);
}

static fs::path root() {
    fs::path r = g_cfg.save_path.empty() ? fs::path("memcard") : fs::path(g_cfg.save_path);
    std::error_code ec; fs::create_directories(r, ec);
    return r;
}

// Card path (absolute or relative to the current directory) -> host path. Returns false if unsafe.
static bool host_path(const std::string& name, fs::path* out, std::string* card_abs = nullptr) {
    std::string p = name;
    for (auto& ch : p) if (ch == '\\') ch = '/';
    if (p.empty() || p[0] != '/') p = (g_cwd.back() == '/' ? g_cwd : g_cwd + "/") + p;
    std::vector<std::string> parts; std::string cur;
    for (size_t i = 0; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/') {
            if (cur == "..") { if (!parts.empty()) parts.pop_back(); }
            else if (!cur.empty() && cur != ".") parts.push_back(cur);
            cur.clear();
        } else cur += p[i];
    }
    fs::path h = root();
    std::string abs = "/";
    for (auto& s : parts) {
        if (s.find(':') != std::string::npos) return false;
        h /= s; abs += s + "/";
    }
    if (abs.size() > 1) abs.pop_back();
    *out = h;
    if (card_abs) *card_abs = abs;
    return true;
}

static bool wildmatch(const char* pat, const char* s) {
    if (!*pat) return !*s;
    if (*pat == '*') return wildmatch(pat + 1, s) || (*s && wildmatch(pat, s + 1));
    if (*s && (*pat == '?' || *pat == *s)) return wildmatch(pat + 1, s + 1);
    return false;
}

struct McFile { FILE* fp = nullptr; };
static McFile g_files[16];

static void fill_time(u32 a) {   // sceMcStDateTime: resv, sec, min, hour, day, month, year(16)
    time_t t = time(nullptr); struct tm* tm = localtime(&t);
    wr8(a + 0, 0); wr8(a + 1, (u8)tm->tm_sec); wr8(a + 2, (u8)tm->tm_min); wr8(a + 3, (u8)tm->tm_hour);
    wr8(a + 4, (u8)tm->tm_mday); wr8(a + 5, (u8)(tm->tm_mon + 1)); wr16(a + 6, (u16)(tm->tm_year + 1900));
}

// ------------------------------------------------------------------ API
HLE(sceMcInit)       { RET(0); }
HLE(sceMcEnd)        { RET(0); }
HLE(sceMcGetSlotMax) { RET(1); }
HLE(sceMcUdCheckNewCard) { RET(0); }

HLE(sceMcGetInfo) {   // (port, slot, type*, free*, format*)
    u32 port = ARG(0);
    if (port != 0) {  // slot 2: no card
        if (ARG(2)) wr32(ARG(2), 0);
        if (ARG(3)) wr32(ARG(3), 0);
        if (ARG(4)) wr32(ARG(4), 0);
        done(MC_GETINFO, -10); RET(0); return;
    }
    if (ARG(2)) wr32(ARG(2), 2);        // PS2 memory card
    if (ARG(3)) wr32(ARG(3), 8000);     // free space in KB clusters
    if (ARG(4)) wr32(ARG(4), 1);        // formatted
    done(MC_GETINFO, g_first_info ? -1 : 0);   // -1 = card was (re)inserted, 0 = same card
    g_first_info = false;
    RET(0);
}

HLE(sceMcSync) {      // (mode, cmd*, result*)
    if (!g_pending) { RET(-1); return; }      // nothing was requested
    if (ARG(1)) wr32(ARG(1), (u32)g_cmd);
    if (ARG(2)) wr32(ARG(2), (u32)g_result);
    g_pending = false;
    RET(1);
}

HLE(sceMcOpen) {      // (port, slot, name, mode)
    std::string name = guest_str(ARG(2)); u32 mode = ARG(3);
    fs::path p;
    if (ARG(0) != 0 || !host_path(name, &p)) { done(MC_OPEN, -4); RET(0); return; }
    int fd = -1;
    for (int i = 0; i < 16; i++) if (!g_files[i].fp) { fd = i; break; }
    if (fd < 0) { done(MC_OPEN, -7); RET(0); return; }
    std::error_code ec;
    bool exists = fs::is_regular_file(p, ec);
    FILE* f = nullptr;
    if (exists) f = fopen(p.string().c_str(), (mode & 2) ? "r+b" : "rb");
    else if (mode & 0x200) f = fopen(p.string().c_str(), "w+b");
    if (!f) { done(MC_OPEN, -4); RET(0); return; }
    g_files[fd].fp = f;
    if (g_cfg.trace_hle) LOG("memcard: open %s mode %X -> fd %d", name.c_str(), mode, fd);
    done(MC_OPEN, fd); RET(0);
}

HLE(sceMcClose) {
    u32 fd = ARG(0);
    if (fd < 16 && g_files[fd].fp) { fclose(g_files[fd].fp); g_files[fd].fp = nullptr; done(MC_CLOSE, 0); }
    else done(MC_CLOSE, -4);
    RET(0);
}

HLE(sceMcSeek) {      // (fd, offset, origin)
    u32 fd = ARG(0);
    if (fd >= 16 || !g_files[fd].fp) { done(MC_SEEK, -4); RET(0); return; }
    fseek(g_files[fd].fp, (long)(s32)ARG(1), (int)ARG(2));
    done(MC_SEEK, (s32)ftell(g_files[fd].fp)); RET(0);
}

HLE(sceMcRead) {      // (fd, buf, size)
    u32 fd = ARG(0), buf = ARG(1), size = ARG(2);
    if (fd >= 16 || !g_files[fd].fp) { done(MC_READ, -4); RET(0); return; }
    std::vector<u8> tmp(size);
    size_t got = fread(tmp.data(), 1, size, g_files[fd].fp);
    for (size_t i = 0; i < got; i++) wr8(buf + (u32)i, tmp[i]);
    done(MC_READ, (s32)got); RET(0);
}

HLE(sceMcWrite) {     // (fd, buf, size)
    u32 fd = ARG(0), buf = ARG(1), size = ARG(2);
    if (fd >= 16 || !g_files[fd].fp) { done(MC_WRITE, -4); RET(0); return; }
    std::vector<u8> tmp(size);
    for (u32 i = 0; i < size; i++) tmp[i] = rd8(buf + i);
    size_t put = fwrite(tmp.data(), 1, size, g_files[fd].fp);
    fflush(g_files[fd].fp);
    done(MC_WRITE, (s32)put); RET(0);
}

HLE(sceMcFlush) { u32 fd = ARG(0); if (fd < 16 && g_files[fd].fp) fflush(g_files[fd].fp); done(MC_FLUSH, 0); RET(0); }

HLE(sceMcMkdir) {     // (port, slot, name)
    fs::path p; std::error_code ec;
    if (ARG(0) != 0 || !host_path(guest_str(ARG(2)), &p)) { done(MC_MKDIR, -4); RET(0); return; }
    if (fs::exists(p, ec)) { done(MC_MKDIR, -4); RET(0); return; }
    fs::create_directories(p, ec);
    done(MC_MKDIR, ec ? -4 : 0); RET(0);
}

HLE(sceMcChdir) {     // (port, slot, newdir, olddir*)
    if (ARG(3)) { for (size_t i = 0; i <= g_cwd.size(); i++) wr8(ARG(3) + (u32)i, i < g_cwd.size() ? (u8)g_cwd[i] : 0); }
    fs::path p; std::string abs; std::error_code ec;
    if (!host_path(guest_str(ARG(2)), &p, &abs) || !fs::is_directory(p, ec)) { done(MC_CHDIR, -4); RET(0); return; }
    g_cwd = abs;
    done(MC_CHDIR, 0); RET(0);
}

HLE(sceMcGetDir) {    // (port, slot, name, mode, maxent, table*)
    std::string name = guest_str(ARG(2));
    u32 mode = ARG(3); s32 maxent = (s32)ARG(4); u32 table = ARG(5);
    if (ARG(0) != 0) { done(MC_GETDIR, -10); RET(0); return; }
    if (mode != 0) { done(MC_GETDIR, 0); RET(0); return; }   // everything was returned by the first call
    std::string dir = name, pat = "*";
    size_t slash = name.find_last_of("/\\");
    if (name.find_first_of("*?") != std::string::npos || slash != std::string::npos) {
        if (slash == std::string::npos) { dir = ""; pat = name; }
        else { dir = name.substr(0, slash + 1); pat = name.substr(slash + 1); }
        if (pat.empty()) pat = "*";
    }
    fs::path p; std::error_code ec;
    if (!host_path(dir.empty() ? "." : dir, &p) || !fs::is_directory(p, ec)) { done(MC_GETDIR, -4); RET(0); return; }
    struct Ent { std::string name; bool isdir; u32 size; };
    std::vector<Ent> ents;
    bool in_subdir = fs::path(p).lexically_relative(root()) != ".";
    if (in_subdir && wildmatch(pat.c_str(), ".")) { ents.push_back({".", true, 0}); ents.push_back({"..", true, 0}); }
    for (auto& e : fs::directory_iterator(p, ec)) {
        std::string n = e.path().filename().string();
        if (!wildmatch(pat.c_str(), n.c_str())) continue;
        bool d = e.is_directory(ec);
        u32 sz = d ? 0 : (u32)fs::file_size(e.path(), ec);
        if (d) { u32 cnt = 2; for (auto& x : fs::directory_iterator(e.path(), ec)) { (void)x; cnt++; } sz = cnt; }
        ents.push_back({n, d, sz});
    }
    s32 n = 0;
    for (auto& e : ents) {
        if (n >= maxent) break;
        u32 t = table + (u32)n * 64;
        for (u32 i = 0; i < 64; i++) wr8(t + i, 0);
        fill_time(t + 0); fill_time(t + 8);
        wr32(t + 16, e.size);
        wr16(t + 20, e.isdir ? 0x8427 : 0x8497);
        for (size_t i = 0; i < e.name.size() && i < 31; i++) wr8(t + 32 + (u32)i, (u8)e.name[i]);
        n++;
    }
    if (g_cfg.trace_hle) LOG("memcard: getdir %s -> %d entries", name.c_str(), n);
    done(MC_GETDIR, n); RET(0);
}

HLE(sceMcDelete) {
    fs::path p; std::error_code ec;
    if (ARG(0) != 0 || !host_path(guest_str(ARG(2)), &p) || !fs::exists(p, ec)) { done(MC_DELETE, -4); RET(0); return; }
    fs::remove(p, ec);
    done(MC_DELETE, ec ? -4 : 0); RET(0);
}

HLE(sceMcRename) {
    fs::path a, b; std::error_code ec;
    if (ARG(0) != 0 || !host_path(guest_str(ARG(2)), &a)) { done(MC_RENAME, -4); RET(0); return; }
    b = a.parent_path() / guest_str(ARG(3));
    fs::rename(a, b, ec);
    done(MC_RENAME, ec ? -4 : 0); RET(0);
}

HLE(sceMcFormat)       { done(MC_FORMAT, 0); RET(0); }
HLE(sceMcUnformat)     { done(MC_UNFORMAT, 0); RET(0); }
HLE(sceMcSetFileInfo)  { done(MC_SETINFO, 0); RET(0); }
HLE(sceMcGetEntSpace)  { done(MC_GETENTSPACE, 1000); RET(0); }
HLE(sceMcChangeThreadPriority) { RET(0); }
