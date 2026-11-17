// Minimal PNG reader for HD texture replacements: 8-bit greyscale, grey+alpha, RGB, RGBA and
// palette images (bit depth 8, or 1/2/4 for palette), not interlaced. Includes a small
// inflate (RFC 1951) so the runtime needs no extra library. Output is 0xAABBGGRR.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <cstdlib>

namespace {
struct Bits {
    const uint8_t* p; size_t n, pos = 0; uint32_t buf = 0; int cnt = 0; bool bad = false;
    Bits(const uint8_t* d, size_t len) : p(d), n(len) {}
    uint32_t get(int k) {
        while (cnt < k) { if (pos >= n) { bad = true; return 0; } buf |= (uint32_t)p[pos++] << cnt; cnt += 8; }
        uint32_t v = buf & ((1u << k) - 1); buf >>= k; cnt -= k; return v;
    }
};
struct Huff { uint16_t count[16] = {}; uint16_t sym[320] = {}; };
bool build(Huff& h, const uint8_t* len, int n) {
    memset(h.count, 0, sizeof h.count);
    for (int i = 0; i < n; i++) h.count[len[i]]++;
    h.count[0] = 0;
    uint16_t offs[16]; offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = offs[i] + h.count[i];
    for (int i = 0; i < n; i++) if (len[i]) h.sym[offs[len[i]]++] = (uint16_t)i;
    return true;
}
int decode(Bits& b, const Huff& h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= (int)b.get(1);
        int c = h.count[len];
        if (code - c < first) return h.sym[index + (code - first)];
        index += c; first += c; first <<= 1; code <<= 1;
        if (b.bad) return -1;
    }
    return -1;
}
const uint16_t LBASE[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
const uint8_t LEXT[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
const uint16_t DBASE[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
const uint8_t DEXT[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

bool inflate(const uint8_t* d, size_t n, std::vector<uint8_t>& out) {
    if (n < 2) return false;
    Bits b(d + 2, n - 2);                       // skip the zlib header
    for (;;) {
        int final = (int)b.get(1), type = (int)b.get(2);
        if (b.bad) return false;
        if (type == 0) {
            b.buf = 0; b.cnt = 0;                   // byte align
            if (b.pos + 4 > b.n) return false;
            uint16_t len = (uint16_t)(b.p[b.pos] | (b.p[b.pos + 1] << 8)); b.pos += 4;
            if (b.pos + len > b.n) return false;
            out.insert(out.end(), b.p + b.pos, b.p + b.pos + len); b.pos += len;
        } else if (type == 1 || type == 2) {
            Huff lit, dist;
            uint8_t lens[320];
            if (type == 1) {
                int i = 0;
                for (; i < 144; i++) lens[i] = 8; for (; i < 256; i++) lens[i] = 9;
                for (; i < 280; i++) lens[i] = 7; for (; i < 288; i++) lens[i] = 8;
                build(lit, lens, 288);
                for (i = 0; i < 30; i++) lens[i] = 5;
                build(dist, lens, 30);
            } else {
                int hlit = (int)b.get(5) + 257, hdist = (int)b.get(5) + 1, hclen = (int)b.get(4) + 4;
                static const uint8_t ord[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
                uint8_t cl[19] = {};
                for (int i = 0; i < hclen; i++) cl[ord[i]] = (uint8_t)b.get(3);
                Huff ch; build(ch, cl, 19);
                int i = 0;
                while (i < hlit + hdist) {
                    int s = decode(b, ch);
                    if (s < 0) return false;
                    if (s < 16) lens[i++] = (uint8_t)s;
                    else {
                        int rep = 0; uint8_t v = 0;
                        if (s == 16) { if (!i) return false; v = lens[i - 1]; rep = 3 + (int)b.get(2); }
                        else if (s == 17) rep = 3 + (int)b.get(3);
                        else rep = 11 + (int)b.get(7);
                        if (i + rep > hlit + hdist) return false;
                        while (rep--) lens[i++] = v;
                    }
                }
                build(lit, lens, hlit); build(dist, lens + hlit, hdist);
            }
            for (;;) {
                int s = decode(b, lit);
                if (s < 0) return false;
                if (s < 256) out.push_back((uint8_t)s);
                else if (s == 256) break;
                else {
                    s -= 257; if (s >= 29) return false;
                    size_t len = LBASE[s] + b.get(LEXT[s]);
                    int ds = decode(b, dist); if (ds < 0 || ds >= 30) return false;
                    size_t dd = DBASE[ds] + b.get(DEXT[ds]);
                    if (dd > out.size()) return false;
                    size_t from = out.size() - dd;
                    for (size_t k = 0; k < len; k++) out.push_back(out[from + k]);
                }
            }
        } else return false;
        if (final) return true;
    }
}
uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
} // namespace

bool png_decode(const uint8_t* data, size_t size, std::vector<uint32_t>& rgba, int& w, int& h);
bool png_read(const std::string& path, std::vector<uint32_t>& rgba, int& w, int& h) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<uint8_t> file;
    { uint8_t buf[65536]; size_t k; while ((k = fread(buf, 1, sizeof buf, f)) > 0) file.insert(file.end(), buf, buf + k); }
    fclose(f);
    return png_decode(file.data(), file.size(), rgba, w, h);
}
bool png_decode(const uint8_t* fdata, size_t fsize, std::vector<uint32_t>& rgba, int& w, int& h) {
    std::vector<uint8_t> file(fdata, fdata + fsize);
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (file.size() < 33 || memcmp(file.data(), sig, 8) != 0) return false;
    size_t p = 8;
    int depth = 0, ctype = 0, interlace = 0;
    std::vector<uint8_t> idat, pal, trns;
    w = h = 0;
    while (p + 12 <= file.size()) {
        uint32_t len = be32(&file[p]);
        const char* t = (const char*)&file[p + 4];
        if (p + 12 + (size_t)len > file.size()) return false;
        const uint8_t* d = &file[p + 8];
        if (!memcmp(t, "IHDR", 4) && len >= 13) { w = (int)be32(d); h = (int)be32(d + 4); depth = d[8]; ctype = d[9]; interlace = d[12]; }
        else if (!memcmp(t, "PLTE", 4)) pal.assign(d, d + len);
        else if (!memcmp(t, "tRNS", 4)) trns.assign(d, d + len);
        else if (!memcmp(t, "IDAT", 4)) idat.insert(idat.end(), d, d + len);
        else if (!memcmp(t, "IEND", 4)) break;
        p += 12 + len;
    }
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || interlace) return false;
    int chans = ctype == 0 ? 1 : ctype == 2 ? 3 : ctype == 3 ? 1 : ctype == 4 ? 2 : ctype == 6 ? 4 : 0;
    if (!chans) return false;
    if (ctype == 3 ? (depth != 1 && depth != 2 && depth != 4 && depth != 8) : depth != 8) return false;
    size_t stride = ((size_t)w * chans * depth + 7) / 8, bpp = std::max<size_t>(1, (size_t)chans * depth / 8);
    std::vector<uint8_t> raw;
    raw.reserve((stride + 1) * h);
    if (!inflate(idat.data(), idat.size(), raw) || raw.size() < (stride + 1) * (size_t)h) return false;
    std::vector<uint8_t> img(stride * h), prev(stride, 0);
    for (int y = 0; y < h; y++) {
        const uint8_t* s = &raw[(stride + 1) * y + 1]; int ft = raw[(stride + 1) * y];
        uint8_t* o = &img[stride * y];
        for (size_t x = 0; x < stride; x++) {
            int a = x >= bpp ? o[x - bpp] : 0, b = prev[x], c = x >= bpp ? prev[x - bpp] : 0, v = s[x];
            switch (ft) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: { int pp = a + b - c, pa = abs(pp - a), pb = abs(pp - b), pc = abs(pp - c); v += (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c); break; }
            }
            o[x] = (uint8_t)v;
        }
        memcpy(prev.data(), o, stride);
    }
    rgba.resize((size_t)w * h);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        const uint8_t* r = &img[stride * y];
        uint32_t R, G, B, A = 255;
        switch (ctype) {
        case 0: R = G = B = r[x]; break;
        case 4: R = G = B = r[x * 2]; A = r[x * 2 + 1]; break;
        case 2: R = r[x * 3]; G = r[x * 3 + 1]; B = r[x * 3 + 2]; break;
        case 6: R = r[x * 4]; G = r[x * 4 + 1]; B = r[x * 4 + 2]; A = r[x * 4 + 3]; break;
        default: {
            int per = 8 / depth, sh = 8 - depth * (x % per + 1);
            uint32_t i = (r[x / per] >> sh) & ((1u << depth) - 1);
            R = i * 3 + 2 < pal.size() ? pal[i * 3] : 0; G = i * 3 + 2 < pal.size() ? pal[i * 3 + 1] : 0; B = i * 3 + 2 < pal.size() ? pal[i * 3 + 2] : 0;
            A = i < trns.size() ? trns[i] : 255; }
        }
        rgba[(size_t)y * w + x] = R | (G << 8) | (B << 16) | (A << 24);
    }
    return true;
}
