// MPEG-2 video decoder (see mpeg2.h). Written from ISO/IEC 13818-2; tables are from Annex B.
#include "mpeg2.h"
#include <cstring>
#include <cmath>
#include <cstdio>
#include <algorithm>
#include <string>
#include <cstdlib>

// ------------------------------------------------------------------ VLC tables
struct Vlc {
    int maxlen = 0;
    std::vector<int32_t> lut;     // (value << 8) | length, length 0 = invalid
    void build(const char* const* codes, const int* values, int n) {
        maxlen = 0;
        for (int i = 0; i < n; i++) maxlen = std::max<int>(maxlen, (int)strlen(codes[i]));
        lut.assign((size_t)1 << maxlen, 0);
        for (int i = 0; i < n; i++) {
            int len = (int)strlen(codes[i]); uint32_t c = 0;
            for (int k = 0; k < len; k++) c = (c << 1) | (codes[i][k] == '1');
            uint32_t first = c << (maxlen - len), count = 1u << (maxlen - len);
            for (uint32_t k = 0; k < count; k++) lut[first + k] = (values[i] * 256) | len;
        }
    }
};

namespace {
// macroblock type flags
enum { MB_Q = 16, MB_F = 8, MB_B = 4, MB_P = 2, MB_I = 1 };
enum { DCT_EOB = -1, DCT_ESC = -2 };

Vlc v_mbai, v_mbi, v_mbp, v_mbb, v_cbp, v_mv, v_dcl, v_dcc, v_dct0, v_dct1;
uint8_t ZIGZAG[64], ALTSCAN[64];
const uint8_t DEFAULT_INTRA[64] = {
    8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38,
    22, 22, 26, 27, 29, 34, 37, 40, 22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58,
    26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83};
const int QSCALE_NL[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};
float g_cos[8][8];

#define RL(r, l) ((r) * 256 + (l))
template <size_t N> void mk(Vlc& v, const char* const (&c)[N], const int (&val)[N]) { v.build(c, val, (int)N); }

struct TablesInit {
    TablesInit() {
        static const char* mbai_c[] = {"1", "011", "010", "0011", "0010", "00011", "00010", "0000111", "0000110", "00001011", "00001010",
            "00001001", "00001000", "00000111", "00000110", "0000010111", "0000010110", "0000010101", "0000010100", "0000010011",
            "0000010010", "00000100011", "00000100010", "00000100001", "00000100000", "00000011111", "00000011110", "00000011101",
            "00000011100", "00000011011", "00000011010", "00000011001", "00000011000", "00000001000", "00000001111"};
        static const int mbai_v[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28,
            29, 30, 31, 32, 33, 34 /* escape */, 35 /* stuffing */};
        mk(v_mbai, mbai_c, mbai_v);
        static const char* mbi_c[] = {"1", "01"};
        static const int mbi_v[] = {MB_I, MB_Q | MB_I};
        mk(v_mbi, mbi_c, mbi_v);
        static const char* mbp_c[] = {"1", "01", "001", "00011", "00010", "00001", "000001"};
        static const int mbp_v[] = {MB_F | MB_P, MB_P, MB_F, MB_I, MB_Q | MB_F | MB_P, MB_Q | MB_P, MB_Q | MB_I};
        mk(v_mbp, mbp_c, mbp_v);
        static const char* mbb_c[] = {"10", "11", "010", "011", "0010", "0011", "00011", "00010", "000011", "000010", "000001"};
        static const int mbb_v[] = {MB_F | MB_B, MB_F | MB_B | MB_P, MB_B, MB_B | MB_P, MB_F, MB_F | MB_P, MB_I,
                                    MB_Q | MB_F | MB_B | MB_P, MB_Q | MB_F | MB_P, MB_Q | MB_B | MB_P, MB_Q | MB_I};
        mk(v_mbb, mbb_c, mbb_v);
        static const char* cbp_c[] = {"111", "1101", "1100", "1011", "1010", "10011", "10010", "10001", "10000", "01111", "01110",
            "01101", "01100", "01011", "01010", "01001", "01000", "001111", "001110", "001101", "001100", "0010111", "0010110",
            "0010101", "0010100", "0010011", "0010010", "0010001", "0010000", "00011111", "00011110", "00011101", "00011100",
            "00011011", "00011010", "00011001", "00011000", "00010111", "00010110", "00010101", "00010100", "00010011",
            "00010010", "00010001", "00010000", "00001111", "00001110", "00001101", "00001100", "00001011", "00001010",
            "00001001", "00001000", "00000111", "00000110", "00000101", "00000100", "000000111", "000000110", "000000101",
            "000000100", "000000011", "000000010", "000000001"};
        static const int cbp_v[] = {60, 4, 8, 16, 32, 12, 48, 20, 40, 28, 44, 52, 56, 1, 61, 2, 62, 24, 36, 3, 63, 5, 9, 17, 33, 6, 10,
            18, 34, 7, 11, 19, 35, 13, 49, 21, 41, 14, 50, 22, 42, 15, 51, 23, 43, 25, 37, 26, 38, 29, 45, 53, 57, 30, 46, 54, 58,
            31, 47, 55, 59, 27, 39, 0};
        mk(v_cbp, cbp_c, cbp_v);
        static const char* mv_c[] = {"1", "01", "001", "0001", "000011", "0000101", "0000100", "0000011", "000001011", "000001010",
            "000001001", "0000010001", "0000010000", "0000001111", "0000001110", "0000001101", "0000001100"};
        static const int mv_v[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        mk(v_mv, mv_c, mv_v);
        static const char* dcl_c[] = {"100", "00", "01", "101", "110", "1110", "11110", "111110", "1111110", "11111110", "111111110", "111111111"};
        static const char* dcc_c[] = {"00", "01", "10", "110", "1110", "11110", "111110", "1111110", "11111110", "111111110", "1111111110", "1111111111"};
        static const int dc_v[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
        mk(v_dcl, dcl_c, dc_v); mk(v_dcc, dcc_c, dc_v);
        // Table B.14 (codes without the sign bit). "11" is run 0 level 1 except as the first
        // coefficient of a non-intra block, which the decoder handles separately.
        static const char* d0_c[] = {"10", "11", "011", "0100", "0101", "00101", "00111", "00110", "000110", "000111", "000101",
            "000100", "0000110", "0000100", "0000111", "0000101", "000001", "00100110", "00100001", "00100101", "00100100",
            "00100111", "00100011", "00100010", "00100000", "0000001010", "0000001100", "0000001011", "0000001111",
            "0000001001", "0000001110", "0000001101", "0000001000", "000000011101", "000000011000", "000000010011",
            "000000010000", "000000011011", "000000010100", "000000011100", "000000010010", "000000011110", "000000010101",
            "000000010001", "000000011111", "000000011010", "000000011001", "000000010111", "000000010110",
            "0000000011010", "0000000011001", "0000000011000", "0000000010111", "0000000010110", "0000000010101",
            "0000000010100", "0000000010011", "0000000010010", "0000000010001", "0000000010000", "0000000011111",
            "0000000011110", "0000000011101", "0000000011100", "0000000011011",
            "00000000011111", "00000000011110", "00000000011101", "00000000011100", "00000000011011", "00000000011010",
            "00000000011001", "00000000011000", "00000000010111", "00000000010110", "00000000010101", "00000000010100",
            "00000000010011", "00000000010010", "00000000010001", "00000000010000",
            "000000000011000", "000000000010111", "000000000010110", "000000000010101", "000000000010100", "000000000010011",
            "000000000010010", "000000000010001", "000000000010000", "000000000011111", "000000000011110", "000000000011101",
            "000000000011100", "000000000011011", "000000000011010", "000000000011001",
            "0000000000010011", "0000000000010010", "0000000000010001", "0000000000010000", "0000000000010100",
            "0000000000011010", "0000000000011001", "0000000000011000", "0000000000010111", "0000000000010110",
            "0000000000010101", "0000000000011111", "0000000000011110", "0000000000011101", "0000000000011100",
            "0000000000011011"};
        static const int d0_v[] = {DCT_EOB, RL(0, 1), RL(1, 1), RL(0, 2), RL(2, 1), RL(0, 3), RL(3, 1), RL(4, 1), RL(1, 2), RL(5, 1),
            RL(6, 1), RL(7, 1), RL(0, 4), RL(2, 2), RL(8, 1), RL(9, 1), DCT_ESC, RL(0, 5), RL(0, 6), RL(1, 3), RL(3, 2), RL(10, 1),
            RL(11, 1), RL(12, 1), RL(13, 1), RL(0, 7), RL(1, 4), RL(2, 3), RL(4, 2), RL(5, 2), RL(14, 1), RL(15, 1), RL(16, 1),
            RL(0, 8), RL(0, 9), RL(0, 10), RL(0, 11), RL(1, 5), RL(2, 4), RL(3, 3), RL(4, 3), RL(6, 2), RL(7, 2), RL(8, 2),
            RL(17, 1), RL(18, 1), RL(19, 1), RL(20, 1), RL(21, 1),
            RL(0, 12), RL(0, 13), RL(0, 14), RL(0, 15), RL(1, 6), RL(1, 7), RL(2, 5), RL(3, 4), RL(5, 3), RL(9, 2), RL(10, 2),
            RL(22, 1), RL(23, 1), RL(24, 1), RL(25, 1), RL(26, 1),
            RL(0, 16), RL(0, 17), RL(0, 18), RL(0, 19), RL(0, 20), RL(0, 21), RL(0, 22), RL(0, 23), RL(0, 24), RL(0, 25),
            RL(0, 26), RL(0, 27), RL(0, 28), RL(0, 29), RL(0, 30), RL(0, 31),
            RL(0, 32), RL(0, 33), RL(0, 34), RL(0, 35), RL(0, 36), RL(0, 37), RL(0, 38), RL(0, 39), RL(0, 40),
            RL(1, 8), RL(1, 9), RL(1, 10), RL(1, 11), RL(1, 12), RL(1, 13), RL(1, 14),
            RL(1, 15), RL(1, 16), RL(1, 17), RL(1, 18), RL(6, 3), RL(11, 2), RL(12, 2), RL(13, 2), RL(14, 2), RL(15, 2), RL(16, 2),
            RL(27, 1), RL(28, 1), RL(29, 1), RL(30, 1), RL(31, 1)};
        mk(v_dct0, d0_c, d0_v);
        // Table B.15 (intra_vlc_format = 1): short codes differ, the long ones match B.14.
        static const char* d1_c[] = {"0110", "10", "010", "110", "00101", "0111", "00111", "000110", "00110", "000111", "0000110",
            "0000100", "11100", "0000111", "0000101", "1111000", "000001", "11101", "000101", "1111001", "00100110", "1111010",
            "00100001", "00100101", "00100100", "000100", "00100111", "11111100", "11111101", "000000100", "000000101",
            "000000111", "0000001101", "1111011", "1111100", "00100011", "00100010", "00100000", "0000001100",
            "000000011100", "000000010010", "000000011110", "000000010101", "000000010001", "000000011111", "000000011010",
            "000000011001", "000000010111", "000000010110", "11111010", "11111011", "11111110", "11111111",
            "0000000010110", "0000000010101", "0000000010100", "0000000010011", "0000000010010", "0000000010001",
            "0000000010000", "0000000011111", "0000000011110", "0000000011101", "0000000011100", "0000000011011",
            "00000000011111", "00000000011110", "00000000011101", "00000000011100", "00000000011011", "00000000011010",
            "00000000011001", "00000000011000", "00000000010111", "00000000010110", "00000000010101", "00000000010100",
            "00000000010011", "00000000010010", "00000000010001", "00000000010000",
            "000000000011000", "000000000010111", "000000000010110", "000000000010101", "000000000010100", "000000000010011",
            "000000000010010", "000000000010001", "000000000010000", "000000000011111", "000000000011110", "000000000011101",
            "000000000011100", "000000000011011", "000000000011010", "000000000011001",
            "0000000000010011", "0000000000010010", "0000000000010001", "0000000000010000", "0000000000010100",
            "0000000000011010", "0000000000011001", "0000000000011000", "0000000000010111", "0000000000010110",
            "0000000000010101", "0000000000011111", "0000000000011110", "0000000000011101", "0000000000011100",
            "0000000000011011"};
        static const int d1_v[] = {DCT_EOB, RL(0, 1), RL(1, 1), RL(0, 2), RL(2, 1), RL(0, 3), RL(3, 1), RL(4, 1), RL(1, 2), RL(5, 1),
            RL(6, 1), RL(7, 1), RL(0, 4), RL(2, 2), RL(8, 1), RL(9, 1), DCT_ESC, RL(0, 5), RL(0, 6), RL(1, 3), RL(3, 2), RL(10, 1),
            RL(11, 1), RL(12, 1), RL(13, 1), RL(0, 7), RL(1, 4), RL(2, 3), RL(4, 2), RL(5, 2), RL(14, 1), RL(15, 1), RL(16, 1),
            RL(0, 8), RL(0, 9), RL(0, 10), RL(0, 11), RL(1, 5), RL(2, 4),
            RL(3, 3), RL(4, 3), RL(6, 2), RL(7, 2), RL(8, 2), RL(17, 1), RL(18, 1), RL(19, 1), RL(20, 1), RL(21, 1),
            RL(0, 12), RL(0, 13), RL(0, 14), RL(0, 15),
            RL(1, 6), RL(1, 7), RL(2, 5), RL(3, 4), RL(5, 3), RL(9, 2), RL(10, 2),
            RL(22, 1), RL(23, 1), RL(24, 1), RL(25, 1), RL(26, 1),
            RL(0, 16), RL(0, 17), RL(0, 18), RL(0, 19), RL(0, 20), RL(0, 21), RL(0, 22), RL(0, 23), RL(0, 24), RL(0, 25),
            RL(0, 26), RL(0, 27), RL(0, 28), RL(0, 29), RL(0, 30), RL(0, 31),
            RL(0, 32), RL(0, 33), RL(0, 34), RL(0, 35), RL(0, 36), RL(0, 37), RL(0, 38), RL(0, 39), RL(0, 40),
            RL(1, 8), RL(1, 9), RL(1, 10), RL(1, 11), RL(1, 12), RL(1, 13), RL(1, 14),
            RL(1, 15), RL(1, 16), RL(1, 17), RL(1, 18), RL(6, 3), RL(11, 2), RL(12, 2), RL(13, 2), RL(14, 2), RL(15, 2), RL(16, 2),
            RL(27, 1), RL(28, 1), RL(29, 1), RL(30, 1), RL(31, 1)};
        mk(v_dct1, d1_c, d1_v);
        // scans
        int i = 0;
        for (int s = 0; s < 15; s++) {
            if (s & 1) { for (int y = std::max(0, s - 7); y <= std::min(7, s); y++) ZIGZAG[i++] = (uint8_t)(y * 8 + (s - y)); }
            else { for (int x = std::max(0, s - 7); x <= std::min(7, s); x++) ZIGZAG[i++] = (uint8_t)((s - x) * 8 + x); }
        }
        static const uint8_t alt[64] = {0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3, 11, 4, 12,
            19, 27, 34, 42, 50, 58, 35, 43, 51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7, 15,
            23, 31, 38, 46, 54, 62, 39, 47, 55, 63};
        memcpy(ALTSCAN, alt, 64);
        for (int u = 0; u < 8; u++)
            for (int x = 0; x < 8; x++) g_cos[u][x] = (float)((u == 0 ? sqrt(0.125) : 0.5) * cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0));
    }
} g_tables_init;

void idct(int* b) {   // separable float IDCT, rounded and clamped to [-256, 255]
    float t[64];
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            float s = 0; for (int u = 0; u < 8; u++) s += g_cos[u][x] * b[y * 8 + u];
            t[y * 8 + x] = s;
        }
    for (int x = 0; x < 8; x++)
        for (int y = 0; y < 8; y++) {
            float s = 0; for (int v = 0; v < 8; v++) s += g_cos[v][y] * t[v * 8 + x];
            int r = (int)floorf(s + 0.5f);
            b[y * 8 + x] = r < -512 ? -512 : r > 511 ? 511 : r;
        }
}
inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
} // namespace

// ------------------------------------------------------------------ bit reader
uint32_t Mpeg2Decoder::peek(int n) {
    uint32_t v = 0;
    size_t byte = bs_pos_ >> 3; int bit = (int)(bs_pos_ & 7);
    uint64_t w = 0;
    for (int k = 0; k < 8; k++) w = (w << 8) | (byte + k < (bs_bits_ >> 3) ? bs_[byte + k] : 0);
    v = (uint32_t)((w << bit) >> (64 - n));
    return n ? v : 0;
}
uint32_t Mpeg2Decoder::get(int n) { uint32_t v = peek(n); bs_pos_ += n; return v; }
int Mpeg2Decoder::vlc(const Vlc& t) {
    int32_t e = t.lut[peek(t.maxlen)];
    int len = e & 255;
    if (!len) { bs_pos_ += 1; return -1000; }
    bs_pos_ += len;
    return e >> 8;
}

Mpeg2Decoder::Mpeg2Decoder() { reset(); }
void Mpeg2Decoder::reset() {
    buf_.clear(); pos_ = 0; dropped_ = 0; scan_pic_ = (size_t)-1; pic_off_ = 0; pts_marks_.clear(); eos_ = false; done_ = false; seq_end_ = false;
    have_seq_ = false; have_ref_[0] = have_ref_[1] = false; pending_ = false;
    memcpy(intra_q_, DEFAULT_INTRA, 64); memset(nonintra_q_, 16, 64);
}
void Mpeg2Decoder::push(const uint8_t* data, size_t n, int64_t pts) {
    if (pos_ > (1 << 20) && pos_ > buf_.size() / 2) {   // drop consumed data
        buf_.erase(buf_.begin(), buf_.begin() + (long)pos_);
        dropped_ += pos_;
        scan_pic_ = (size_t)-1;
        for (auto& m : pts_marks_) m.first = m.first >= pos_ ? m.first - pos_ : 0;
        pos_ = 0;
    }
    if (pts >= 0) pts_marks_.push_back({buf_.size(), pts});
    buf_.insert(buf_.end(), data, data + n);
}

static size_t next_sc(const std::vector<uint8_t>& b, size_t from) {
    for (size_t i = from; i + 3 < b.size(); i++)
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) return i;
    return std::string::npos;
}

void Mpeg2Decoder::parse_sequence(const uint8_t* p, size_t n) {
    if (n < 8) return;
    width_ = (p[0] << 4) | (p[1] >> 4); height_ = ((p[1] & 15) << 8) | p[2];
    mbw_ = (width_ + 15) / 16; mbh_ = (height_ + 15) / 16;
    bs_ = p; bs_bits_ = n * 8; bs_pos_ = 7 * 8 - 2;   // after aspect/frame rate/bit rate/marker/vbv
    bs_pos_ = 4 * 8 + 18 + 1 + 10 + 1;                 // size(24) aspect(4) rate(4) | bitrate 18, marker, vbv 10, constrained
    bs_pos_ = 24 + 4 + 4 + 18 + 1 + 10 + 1;
    if (get(1)) for (int i = 0; i < 64; i++) intra_q_[ZIGZAG[i]] = (uint8_t)get(8);
    else memcpy(intra_q_, DEFAULT_INTRA, 64);
    if (get(1)) for (int i = 0; i < 64; i++) nonintra_q_[ZIGZAG[i]] = (uint8_t)get(8);
    else memset(nonintra_q_, 16, 64);
    have_seq_ = true;
}

void Mpeg2Decoder::parse_extension(const uint8_t* p, size_t n) {
    if (n < 1) return;
    bs_ = p; bs_bits_ = n * 8; bs_pos_ = 0;
    int id = (int)get(4);
    if (id == 8) {           // picture coding extension
        fcode_[0][0] = (int)get(4); fcode_[0][1] = (int)get(4); fcode_[1][0] = (int)get(4); fcode_[1][1] = (int)get(4);
        dc_prec_ = (int)get(2); pic_struct_ = (int)get(2); get(1); fpfd_ = get(1); cmv_ = get(1); qst_ = get(1);
        ivf_ = get(1); alt_ = get(1);
    } else if (id == 3) {    // quant matrix extension
        if (get(1)) for (int i = 0; i < 64; i++) intra_q_[ZIGZAG[i]] = (uint8_t)get(8);
        if (get(1)) for (int i = 0; i < 64; i++) nonintra_q_[ZIGZAG[i]] = (uint8_t)get(8);
    }
}

bool Mpeg2Decoder::next_frame(Mpeg2Frame& out) {
    for (;;) {
        size_t s = next_sc(buf_, pos_);
        if (s == std::string::npos) {
            if (eos_) {
                if (pending_) { out = ref_[1].f; pending_ = false; return true; }
                done_ = true;
            }
            return false;
        }
        uint8_t code = buf_[s + 3];
        if (code == 0x00) {   // picture: runs until the next picture / GOP / sequence start code
            size_t e = (scan_pic_ == s && scan_from_ > s + 4) ? scan_from_ : s + 4;
            for (;;) {
                e = next_sc(buf_, e);
                if (e == std::string::npos) break;
                uint8_t c = buf_[e + 3];
                if (c == 0x00 || c == 0xB3 || c == 0xB8 || c == 0xB7) break;
                e += 4;
            }
            if (e == std::string::npos) {
                // resume the search for the picture's end here when more data arrives
                scan_pic_ = s; scan_from_ = buf_.size() > s + 7 ? buf_.size() - 3 : s + 4;
                if (!eos_) return false;
                e = buf_.size();
            }
            scan_pic_ = (size_t)-1;
            int64_t pts = -1;
            for (size_t k = 0; k < pts_marks_.size(); k++)
                if (pts_marks_[k].first <= s + 3) { pts = pts_marks_[k].second; }
            while (!pts_marks_.empty() && pts_marks_.front().first <= s + 3) pts_marks_.erase(pts_marks_.begin());
            pos_ = e;
            if (!have_seq_) continue;
            seq_end_ = false;
            pic_off_ = dropped_ + s;
            if (on_picture) { int64_t t = on_picture(); if (t >= 0) pts = t; }
            decode_picture(&buf_[s + 4], e - s - 4, pts);
            // display order: B pictures right away, references one step late
            if (cur_.type == 3) { out = cur_.f; return true; }
            bool show = pending_;
            Mpeg2Frame prev;
            if (show) prev = ref_[1].f;
            std::swap(ref_[0], ref_[1]); have_ref_[0] = have_ref_[1];
            ref_[1] = cur_; have_ref_[1] = true;
            pending_ = true;
            if (show) { out = prev; return true; }
            continue;
        }
        size_t e = next_sc(buf_, s + 4);
        if (e == std::string::npos) { if (!eos_) return false; e = buf_.size(); }
        if (code == 0xB7) {   // sequence end: show the last reference picture
            pos_ = s + 4;
            if (pending_) { out = ref_[1].f; pending_ = false; seq_end_ = true; return true; }
            seq_end_ = true;
            continue;
        }
        if (code == 0xB3) { parse_sequence(&buf_[s + 4], e - s - 4); seq_end_ = false; }
        else if (code == 0xB5) parse_extension(&buf_[s + 4], e - s - 4);
        pos_ = e;
    }
}

void Mpeg2Decoder::decode_picture(const uint8_t* p, size_t n, int64_t pts) {
    bs_ = p; bs_bits_ = n * 8; bs_pos_ = 0;
    get(10);
    ptype_ = (int)get(3);
    // picture coding extension and slices follow as separate start-code units inside [p, p+n)
    std::vector<uint8_t> tmp(p, p + n);
    cur_.type = ptype_;
    Mpeg2Frame& f = cur_.f;
    f.type = ptype_;
    f.width = width_; f.height = height_; f.stride = mbw_ * 16; f.pts = pts;
    f.y.assign((size_t)f.stride * mbh_ * 16, 0);
    f.cb.assign((size_t)(f.stride / 2) * mbh_ * 8, 128);
    f.cr.assign((size_t)(f.stride / 2) * mbh_ * 8, 128);
    if ((ptype_ == 2 && !have_ref_[1]) || (ptype_ == 3 && (!have_ref_[0] || !have_ref_[1]))) {
        // missing reference (stream started mid-GOP): show grey
        return;
    }
    size_t i = 0;
    while ((i = next_sc(tmp, i)) != std::string::npos) {
        uint8_t c = tmp[i + 3];
        size_t e = next_sc(tmp, i + 4); if (e == std::string::npos) e = tmp.size();
        if (c == 0xB5) parse_extension(&tmp[i + 4], e - i - 4);
        else if (c >= 0x01 && c <= 0xAF) {
            if (pic_struct_ != 3) { static bool told = false; if (!told) { told = true; fprintf(stderr, "mpeg2: field pictures are not supported\n"); } }
            else decode_slice(c - 1, &tmp[i + 4], e - i - 4);
        }
        i = e;
    }
}

int Mpeg2Decoder::read_motion(int fcode, int pred) {
    int code = vlc(v_mv);
    if (code == -1000) return pred;
    if (code && get(1)) code = -code;
    int r_size = fcode - 1, f = 1 << r_size;
    int delta;
    if (code == 0 || f == 1) delta = code;
    else {
        int res = (int)get(r_size);
        delta = ((std::abs(code) - 1) * f) + res + 1;
        if (code < 0) delta = -delta;
    }
    int low = -16 * f, high = 16 * f - 1, range = 32 * f;
    int v = pred + delta;
    if (v < low) v += range;
    if (v > high) v -= range;
    return v;
}

bool Mpeg2Decoder::read_block(int b, bool intra, int* blk) {
    memset(blk, 0, 64 * sizeof(int));
    const uint8_t* scan = alt_ ? ALTSCAN : ZIGZAG;
    const uint8_t* W = intra ? intra_q_ : nonintra_q_;
    int idx = 0;
    if (intra) {
        int c = b < 4 ? 0 : b - 3;
        int size = vlc(c == 0 ? v_dcl : v_dcc);
        if (size < 0) return false;
        int diff = 0;
        if (size) { int bits = (int)get(size); diff = bits < (1 << (size - 1)) ? bits - (1 << size) + 1 : bits; }
        dc_pred_[c] += diff;
        blk[0] = dc_pred_[c] * (8 >> dc_prec_);
        idx = 1;
    }
    const Vlc& T = (intra && ivf_) ? v_dct1 : v_dct0;
    bool first = !intra;
    int sum = blk[0];
    for (;;) {
        int run, level;
        if (first && peek(1)) { skip(1); run = 0; level = get(1) ? -1 : 1; }
        else {
            int v = vlc(T);
            if (v == DCT_EOB) break;
            if (v == -1000) return false;
            if (v == DCT_ESC) { run = (int)get(6); level = (int)get(12); if (level & 0x800) level -= 0x1000; }
            else { run = v >> 8; level = v & 255; if (get(1)) level = -level; }
        }
        first = false;
        idx += run;
        if (idx > 63) return false;
        int pos = scan[idx++];
        int val;
        if (intra) val = (level * 2 * W[pos] * qscale_) / 32;
        else val = ((2 * level + (level > 0 ? 1 : -1)) * W[pos] * qscale_) / 32;
        val = val < -2048 ? -2048 : val > 2047 ? 2047 : val;
        blk[pos] = val;
        sum += val;
        if (!more()) break;
    }
    if (!(sum & 1)) blk[63] ^= 1;   // mismatch control
    return true;
}

void Mpeg2Decoder::add_block(int mbx, int mby, int b, int dct_type, bool intra, int* blk) {
    idct(blk);
    Mpeg2Frame& f = cur_.f;
    uint8_t* dst; int stride;
    if (b < 4) {
        stride = f.stride;
        int bx = mbx * 16 + (b & 1) * 8;
        if (dct_type) { dst = &f.y[(size_t)(mby * 16 + (b >> 1)) * stride + bx]; stride *= 2; }
        else dst = &f.y[(size_t)(mby * 16 + (b >> 1) * 8) * stride + bx];
    } else {
        stride = f.stride / 2;
        dst = &(b == 4 ? f.cb : f.cr)[(size_t)(mby * 8) * stride + mbx * 8];
    }
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            uint8_t& d = dst[y * stride + x];
            d = clamp8(intra ? blk[y * 8 + x] : d + blk[y * 8 + x]);
        }
}

// Copies (or averages into) a w x h block from a reference plane at half-pel position.
static void mc_block(const uint8_t* ref, int rstride, int rw, int rh, int x, int y, int mvx, int mvy,
                     uint8_t* dst, int dstride, int w, int h, bool avg) {
    int ix = x + (mvx >> 1), iy = y + (mvy >> 1), hx = mvx & 1, hy = mvy & 1;
    for (int j = 0; j < h; j++) {
        int y0 = std::min(std::max(iy + j, 0), rh - 1), y1 = std::min(std::max(iy + j + hy, 0), rh - 1);
        for (int i = 0; i < w; i++) {
            int x0 = std::min(std::max(ix + i, 0), rw - 1), x1 = std::min(std::max(ix + i + hx, 0), rw - 1);
            int v;
            if (!hx && !hy) v = ref[y0 * rstride + x0];
            else if (hx && !hy) v = (ref[y0 * rstride + x0] + ref[y0 * rstride + x1] + 1) >> 1;
            else if (!hx && hy) v = (ref[y0 * rstride + x0] + ref[y1 * rstride + x0] + 1) >> 1;
            else v = (ref[y0 * rstride + x0] + ref[y0 * rstride + x1] + ref[y1 * rstride + x0] + ref[y1 * rstride + x1] + 2) >> 2;
            uint8_t& d = dst[j * dstride + i];
            d = avg ? (uint8_t)((d + v + 1) >> 1) : (uint8_t)v;
        }
    }
}

void Mpeg2Decoder::predict(int mbx, int mby, int type, int motion_type, const int mv[2][2][2], const int fsel[2][2]) {
    Mpeg2Frame& f = cur_.f;
    bool avg = false;
    for (int s = 0; s < 2; s++) {
        bool use = s == 0 ? (type & MB_F) != 0 : (type & MB_B) != 0;
        if (!use) continue;
        const Mpeg2Frame& r = (ptype_ == 2) ? ref_[1].f : (s == 0 ? ref_[0].f : ref_[1].f);
        int ys = f.stride, cs = f.stride / 2, H = mbh_ * 16;
        if (motion_type == 1) {    // field prediction in a frame picture: each field separately
            for (int fld = 0; fld < 2; fld++) {
                int mvx = mv[fld][s][0], mvy = mv[fld][s][1];
                int sel = fsel[fld][s];
                mc_block(&r.y[sel * ys], ys * 2, ys, H / 2, mbx * 16, mby * 8, mvx, mvy, &f.y[(size_t)(mby * 16 + fld) * ys + mbx * 16], ys * 2, 16, 8, avg);
                int cmx = mvx / 2, cmy = mvy / 2;
                mc_block(&r.cb[sel * cs], cs * 2, cs, H / 4, mbx * 8, mby * 4, cmx, cmy, &f.cb[(size_t)(mby * 8 + fld) * cs + mbx * 8], cs * 2, 8, 4, avg);
                mc_block(&r.cr[sel * cs], cs * 2, cs, H / 4, mbx * 8, mby * 4, cmx, cmy, &f.cr[(size_t)(mby * 8 + fld) * cs + mbx * 8], cs * 2, 8, 4, avg);
            }
        } else {
            int mvx = mv[0][s][0], mvy = mv[0][s][1];
            mc_block(r.y.data(), ys, ys, H, mbx * 16, mby * 16, mvx, mvy, &f.y[(size_t)(mby * 16) * ys + mbx * 16], ys, 16, 16, avg);
            int cmx = mvx / 2, cmy = mvy / 2;
            mc_block(r.cb.data(), cs, cs, H / 2, mbx * 8, mby * 8, cmx, cmy, &f.cb[(size_t)(mby * 8) * cs + mbx * 8], cs, 8, 8, avg);
            mc_block(r.cr.data(), cs, cs, H / 2, mbx * 8, mby * 8, cmx, cmy, &f.cr[(size_t)(mby * 8) * cs + mbx * 8], cs, 8, 8, avg);
        }
        avg = true;
    }
}

void Mpeg2Decoder::decode_slice(int row, const uint8_t* p, size_t n) {
    bs_ = p; bs_bits_ = n * 8; bs_pos_ = 0;
    int qcode = (int)get(5);
    qscale_ = qst_ ? QSCALE_NL[qcode] : qcode * 2;
    while (get(1)) get(8);   // extra_information_slice
    int reset_dc = 1 << (7 + dc_prec_);
    dc_pred_[0] = dc_pred_[1] = dc_pred_[2] = reset_dc;
    memset(pmv_, 0, sizeof pmv_);
    int mbx = -1;
    bool first = true;
    int blk[64];
    while (bs_pos_ < bs_bits_ && peek(23) != 0) {
        int inc = 0;
        for (;;) {
            int v = vlc(v_mbai);
            if (v == 34) { inc += 33; continue; }
            if (v == 35) continue;
            if (v < 0) return;
            inc += v; break;
        }
        if (!first) {   // skipped macroblocks
            for (int k = 1; k < inc; k++) {
                int sx = mbx + k;
                if (sx >= mbw_) break;
                dc_pred_[0] = dc_pred_[1] = dc_pred_[2] = reset_dc;
                if (ptype_ == 2) {
                    memset(pmv_, 0, sizeof pmv_);
                    int zero[2][2][2] = {}; int fs[2][2] = {};
                    predict(sx, row, MB_F, 2, zero, fs);
                } else if (ptype_ == 3) {
                    predict(sx, row, last_mb_type_ & (MB_F | MB_B), last_motion_type_, last_mv_, last_fsel_);
                }
            }
            mbx += inc;
        } else { mbx = inc - 1; first = false; }
        if (mbx >= mbw_) return;
        int type = vlc(ptype_ == 1 ? v_mbi : ptype_ == 2 ? v_mbp : v_mbb);
        if (type < 0) return;
        int motion_type = 2, dct_type = 0;
        if ((type & (MB_F | MB_B)) && !fpfd_) motion_type = (int)get(2);
        if (!fpfd_ && (type & (MB_I | MB_P))) dct_type = (int)get(1);
        if (type & MB_Q) { int qc = (int)get(5); qscale_ = qst_ ? QSCALE_NL[qc] : qc * 2; }
        int mv[2][2][2] = {}; int fsel[2][2] = {};
        for (int s = 0; s < 2; s++) {
            bool has = s == 0 ? ((type & MB_F) || ((type & MB_I) && cmv_)) : (type & MB_B) != 0;
            if (!has) continue;
            if (motion_type == 1) {
                for (int r = 0; r < 2; r++) {
                    fsel[r][s] = (int)get(1);
                    mv[r][s][0] = pmv_[r][s][0] = read_motion(fcode_[s][0], pmv_[r][s][0]);
                    int vy = read_motion(fcode_[s][1], pmv_[r][s][1] >> 1);
                    mv[r][s][1] = vy; pmv_[r][s][1] = vy * 2;
                }
            } else {
                int vx = read_motion(fcode_[s][0], pmv_[0][s][0]);
                int vy = read_motion(fcode_[s][1], pmv_[0][s][1]);
                if (motion_type == 3) { static bool told = false; if (!told) { told = true; fprintf(stderr, "mpeg2: dual prime not supported\n"); } }
                pmv_[0][s][0] = pmv_[1][s][0] = vx; pmv_[0][s][1] = pmv_[1][s][1] = vy;
                mv[0][s][0] = vx; mv[0][s][1] = vy;
            }
        }
        if ((type & MB_I) && cmv_) get(1);
        int cbp = (type & MB_P) ? vlc(v_cbp) : ((type & MB_I) ? 63 : 0);
        if (cbp < 0) return;
        if (type & MB_I) {
            memset(pmv_, 0, sizeof pmv_);
            for (int b = 0; b < 6; b++) { if (!read_block(b, true, blk)) return; add_block(mbx, row, b, dct_type, true, blk); }
        } else {
            dc_pred_[0] = dc_pred_[1] = dc_pred_[2] = reset_dc;
            int ptype = type;
            if (ptype_ == 2 && !(type & MB_F)) {   // P picture "no motion compensation": zero vector
                memset(pmv_, 0, sizeof pmv_);
                ptype |= MB_F; motion_type = 2;
            }
            predict(mbx, row, ptype, motion_type, mv, fsel);
            for (int b = 0; b < 6; b++)
                if (cbp & (32 >> b)) { if (!read_block(b, false, blk)) return; add_block(mbx, row, b, dct_type, false, blk); }
            last_mb_type_ = ptype; last_motion_type_ = motion_type;
            memcpy(last_mv_, mv, sizeof mv); memcpy(last_fsel_, fsel, sizeof fsel);
        }
        if (type & MB_I) { last_mb_type_ = type; }
    }
}

void mpeg2_to_rgba(const Mpeg2Frame& f, uint32_t* out, int alpha) {
    for (int y = 0; y < f.height; y++)
        for (int x = 0; x < f.width; x++) {
            int Y = f.y[(size_t)y * f.stride + x] - 16;
            int U = f.cb[(size_t)(y / 2) * (f.stride / 2) + x / 2] - 128, V = f.cr[(size_t)(y / 2) * (f.stride / 2) + x / 2] - 128;
            int r = (298 * Y + 409 * V + 128) >> 8, g = (298 * Y - 100 * U - 208 * V + 128) >> 8, b = (298 * Y + 516 * U + 128) >> 8;
            out[(size_t)y * f.width + x] = (uint32_t)clamp8(r) | ((uint32_t)clamp8(g) << 8) | ((uint32_t)clamp8(b) << 16) | ((uint32_t)alpha << 24);
        }
}
