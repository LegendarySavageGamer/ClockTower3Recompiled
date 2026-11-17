// Disc access: either a .iso image (ISO9660) or an extracted disc folder.
// Extracted folders get synthetic sector numbers so sceCdRead(lsn) still works.
#include "runtime.h"
#include <map>
#include <vector>
#include <algorithm>
#include <filesystem>
namespace fs = std::filesystem;

// 64-bit file offsets (disc images are larger than 2 GB; long is 32-bit on Windows)
#ifdef _WIN32
#define fseek64 _fseeki64
#else
#define fseek64 fseeko
#endif

static FILE* g_iso = nullptr;
static std::string g_root;
struct DiscFile { std::string host; u32 lsn, size; };
static std::map<std::string, DiscFile> g_files;  // key: upper-case path like "\DATA\CT3PACK.DAT"

static std::string norm(std::string s) {
    for (auto& ch : s) { if (ch == '/') ch = '\\'; ch = (char)toupper((unsigned char)ch); }
    auto semi = s.find(';'); if (semi != std::string::npos) s.resize(semi);
    for (const char* pfx : {"CDROM0:", "CDROM:", "HOST0:", "HOST:"})
        if (s.rfind(pfx, 0) == 0) { s = s.substr(strlen(pfx)); break; }
    if (s.empty() || s[0] != '\\') s = "\\" + s;
    return s;
}

static void iso_scan(u32 lsn, u32 size, const std::string& prefix, int depth) {
    if (depth > 8) return;
    std::vector<u8> buf(size);
    fseek64(g_iso, (s64)lsn * 2048, SEEK_SET);
    if (fread(buf.data(), 1, size, g_iso) != size) return;
    for (u32 off = 0; off < size;) {
        u8 len = buf[off];
        if (len == 0) { off = (off / 2048 + 1) * 2048; continue; }
        u32 flsn, fsize; memcpy(&flsn, &buf[off + 2], 4); memcpy(&fsize, &buf[off + 10], 4);
        u8 flags = buf[off + 25], nlen = buf[off + 32];
        std::string name((const char*)&buf[off + 33], nlen);
        if (!(nlen == 1 && (name[0] == 0 || name[0] == 1))) {
            std::string path = prefix + "\\" + name;
            if (flags & 2) iso_scan(flsn, fsize, path, depth + 1);
            else g_files[norm(path)] = DiscFile{"", flsn, fsize};
        }
        off += len;
    }
}

bool disc_open(const std::string& path) {
    if (path.empty()) return false;
    if (fs::is_regular_file(path)) {
        g_iso = fopen(path.c_str(), "rb");
        if (!g_iso) return false;
        u8 pvd[2048]; fseek64(g_iso, 16 * 2048, SEEK_SET);
        if (fread(pvd, 1, 2048, g_iso) != 2048 || memcmp(pvd + 1, "CD001", 5)) { LOG("not an ISO9660 image: %s", path.c_str()); return false; }
        u32 rlsn, rsize; memcpy(&rlsn, pvd + 156 + 2, 4); memcpy(&rsize, pvd + 156 + 10, 4);
        iso_scan(rlsn, rsize, "", 0);
        LOG("disc: ISO %s, %zu files", path.c_str(), g_files.size());
        return true;
    }
    if (fs::is_directory(path)) {
        g_root = path;
        u32 next = 1000;  // synthetic LSNs
        std::vector<fs::path> all;
        for (auto& e : fs::recursive_directory_iterator(path)) if (e.is_regular_file()) all.push_back(e.path());
        std::sort(all.begin(), all.end());
        for (auto& p : all) {
            std::string rel = fs::relative(p, path).string();
            u32 size = (u32)fs::file_size(p);
            g_files[norm(rel)] = DiscFile{p.string(), next, size};
            next += (size + 2047) / 2048 + 16;
        }
        LOG("disc: folder %s, %zu files", path.c_str(), g_files.size());
        return true;
    }
    LOG("disc path not found: %s", path.c_str());
    return false;
}

static bool hidden_movie(const std::string& normalized) {
    return g_cfg.no_movies && normalized.find("\\MOVIE") != std::string::npos;
}

bool disc_find(const std::string& name, u32* lsn, u32* size) {
    if (hidden_movie(norm(name))) return false;
    auto it = g_files.find(norm(name));
    if (it == g_files.end()) return false;
    *lsn = it->second.lsn; *size = it->second.size;
    return true;
}

bool disc_read_sectors(u32 lsn, u32 count, void* dst) {
    TScope ts_(T_DISC);
    if (g_iso) {
        fseek64(g_iso, (s64)lsn * 2048, SEEK_SET);
        return fread(dst, 2048, count, g_iso) == count;
    }
    memset(dst, 0, (size_t)count * 2048);
    for (auto& kv : g_files) {
        const DiscFile& f = kv.second;
        u32 nsec = (f.size + 2047) / 2048;
        if (lsn >= f.lsn && lsn < f.lsn + nsec) {
            FILE* fp = fopen(f.host.c_str(), "rb"); if (!fp) return false;
            fseek64(fp, (s64)(lsn - f.lsn) * 2048, SEEK_SET);
            size_t got = fread(dst, 1, (size_t)count * 2048, fp); (void)got;
            fclose(fp);
            return true;
        }
    }
    LOG("disc_read_sectors: lsn %u not inside any file", lsn);
    return false;
}

// Host-side file handles for sceOpen("cdrom0:\\...") style access.
struct HostFile { FILE* fp = nullptr; u32 lsn = 0, size = 0, pos = 0; bool iso = false; };
static std::vector<HostFile> g_handles(64);

long host_open(const std::string& guest_path, int) {
    if (hidden_movie(norm(guest_path))) return -1;
    auto it = g_files.find(norm(guest_path));
    if (it == g_files.end()) return -1;
    for (int i = 3; i < (int)g_handles.size(); i++) {
        if (g_handles[i].fp || g_handles[i].iso) continue;
        HostFile& h = g_handles[i];
        h.lsn = it->second.lsn; h.size = it->second.size; h.pos = 0;
        if (g_iso) h.iso = true; else h.fp = fopen(it->second.host.c_str(), "rb");
        return i;
    }
    return -1;
}
long host_read(int fd, void* dst, u32 n) {
    TScope ts_(T_DISC);
    if (fd < 0 || fd >= (int)g_handles.size()) return -1;
    HostFile& h = g_handles[fd];
    if (h.pos >= h.size) return 0;
    if (n > h.size - h.pos) n = h.size - h.pos;
    size_t got;
    if (h.iso) { fseek64(g_iso, (s64)h.lsn * 2048 + h.pos, SEEK_SET); got = fread(dst, 1, n, g_iso); }
    else { fseek(h.fp, h.pos, SEEK_SET); got = fread(dst, 1, n, h.fp); }
    h.pos += (u32)got; return (long)got;
}
long host_seek(int fd, s32 off, int whence) {
    if (fd < 0 || fd >= (int)g_handles.size()) return -1;
    HostFile& h = g_handles[fd];
    s64 p = whence == 0 ? off : whence == 1 ? (s64)h.pos + off : (s64)h.size + off;
    if (p < 0) p = 0;
    h.pos = (u32)p; return (long)p;
}
void host_close(int fd) {
    if (fd < 0 || fd >= (int)g_handles.size()) return;
    if (g_handles[fd].fp) fclose(g_handles[fd].fp);
    g_handles[fd] = HostFile();
}
