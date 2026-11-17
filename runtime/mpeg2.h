// Small MPEG-2 video decoder (ISO 13818-2 main profile, 4:2:0) for the game's movies.
// Supports I/P/B frame pictures with frame or field motion compensation and frame/field DCT.
#pragma once
#include <cstdint>
#include <vector>
#include <cstddef>
#include <functional>

struct Mpeg2Frame {
    int width = 0, height = 0;          // picture size (multiple of 16 internally)
    std::vector<uint8_t> y, cb, cr;     // planes: y is stride w16, chroma stride w16/2
    int stride = 0;
    int64_t pts = -1;
    int type = 0;                       // 1 I, 2 P, 3 B
};

class Mpeg2Decoder {
public:
    Mpeg2Decoder();
    void reset();
    void push(const uint8_t* data, size_t n, int64_t pts = -1);   // append elementary stream bytes
    void set_end_of_stream() { eos_ = true; }
    // Decodes until a picture is ready for display; returns false if more data is needed.
    bool next_frame(Mpeg2Frame& out);
    int width() const { return width_; }
    int height() const { return height_; }
    bool has_sequence() const { return have_seq_; }
    size_t buffered() const { return buf_.size() - pos_; }
    bool finished() const { return (eos_ && done_) || seq_end_; }
    bool has_pending() const { return pending_; }
    void drop_pending() { pending_ = false; }
    // Called when a picture starts decoding (decode order); returns its timestamp (or -1).
    std::function<int64_t()> on_picture;
    // Stream offset (bytes pushed since reset) of the picture start code being decoded.
    uint64_t picture_offset() const { return pic_off_; }
    uint64_t total_pushed() const { return dropped_ + buf_.size(); }

private:
    struct Pic { Mpeg2Frame f; int type = 0; };
    // bitstream
    std::vector<uint8_t> buf_;
    size_t pos_ = 0;                    // byte position of the next unparsed start code
    uint64_t dropped_ = 0, pic_off_ = 0;
    size_t scan_pic_ = (size_t)-1, scan_from_ = 0;   // incremental search for a picture's end
    std::vector<std::pair<size_t, int64_t>> pts_marks_;
    bool eos_ = false, done_ = false, seq_end_ = false;
    // sequence state
    bool have_seq_ = false;
    int width_ = 0, height_ = 0, mbw_ = 0, mbh_ = 0;
    uint8_t intra_q_[64], nonintra_q_[64];
    // picture state
    int ptype_ = 0, fcode_[2][2] = {{15, 15}, {15, 15}}, dc_prec_ = 0, pic_struct_ = 3;
    bool fpfd_ = true, cmv_ = false, qst_ = false, ivf_ = false, alt_ = false;
    Pic ref_[2];                        // 0 = older reference, 1 = newer
    bool have_ref_[2] = {false, false};
    bool pending_ = false;              // ref_[1] waits to be shown
    Pic cur_;
    // macroblock decoding state
    const uint8_t* bs_ = nullptr; size_t bs_bits_ = 0, bs_pos_ = 0;
    int qscale_ = 0, dc_pred_[3] = {0, 0, 0};
    int pmv_[2][2][2] = {};
    int last_mb_type_ = 0, last_motion_type_ = 2;
    int last_mv_[2][2][2] = {}; int last_fsel_[2][2] = {};

    bool find_picture(size_t& start, size_t& end);
    void parse_sequence(const uint8_t* p, size_t n);
    void parse_extension(const uint8_t* p, size_t n);
    void decode_picture(const uint8_t* p, size_t n, int64_t pts);
    void decode_slice(int row, const uint8_t* p, size_t n);
    void decode_macroblock(int mbx, int mby, int type, int motion_type, int dct_type, bool skipped);
    void predict(int mbx, int mby, int type, int motion_type, const int mv[2][2][2], const int fsel[2][2]);
    void add_block(int mbx, int mby, int b, int dct_type, bool intra, int* blk);
    // bit reader
    uint32_t peek(int n);
    uint32_t get(int n);
    void skip(int n) { bs_pos_ += n; }
    bool more() const { return bs_pos_ < bs_bits_; }
    int vlc(const struct Vlc& t);
    int read_motion(int fcode, int pred);
    bool read_block(int b, bool intra, int* blk);
};

// YCbCr (BT.601, studio range) to RGBA, as the PS2's IPU does it.
void mpeg2_to_rgba(const Mpeg2Frame& f, uint32_t* out, int alpha);
