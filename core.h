// Portable part: ZIP reading, inflate, DDS parsing, fingerprints.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace tm_ {
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

// ---- raw DEFLATE (RFC 1951) ----
struct Inflater {
    const Bytes& in; size_t pos = 0; uint32_t buf = 0; int cnt = 0;
    struct Huff { uint16_t count[16]; uint16_t sym[288]; };
    uint32_t bits(int n) {
        while (cnt < n) {
            if (pos >= in.size()) throw std::runtime_error("truncated data");
            buf |= uint32_t(in[pos++]) << cnt; cnt += 8;
        }
        uint32_t v = buf & ((1u << n) - 1); buf >>= n; cnt -= n; return v;
    }
    static void build(Huff& h, const uint8_t* len, int n) {
        uint16_t off[16] = {};
        std::memset(h.count, 0, sizeof h.count);
        for (int i = 0; i < n; i++) h.count[len[i]]++;
        h.count[0] = 0;
        for (int i = 1; i < 15; i++) off[i + 1] = off[i] + h.count[i];
        for (int i = 0; i < n; i++) if (len[i]) h.sym[off[len[i]]++] = uint16_t(i);
    }
    int decode(const Huff& h) {
        int code = 0, first = 0, index = 0;
        for (int l = 1; l < 16; l++) {
            code |= int(bits(1));
            int c = h.count[l];
            if (code - first < c) return h.sym[index + code - first];
            index += c; first = (first + c) << 1; code <<= 1;
        }
        throw std::runtime_error("bad code");
    }
    Bytes run(size_t expected) {
        static const int lb[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
        static const int le[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
        static const int db[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
        static const int order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
        Bytes out; out.reserve(expected);
        uint32_t last;
        do {
            last = bits(1);
            uint32_t type = bits(2);
            if (type == 0) {
                buf = 0; cnt = 0;
                uint32_t n = bits(16); bits(16);
                while (n--) out.push_back(uint8_t(bits(8)));
                continue;
            }
            if (type == 3) throw std::runtime_error("bad block");
            uint8_t len[320] = {};
            int nl = 288, nd = 30;
            if (type == 1) {
                for (int i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
                for (int i = 0; i < 30; i++) len[288 + i] = 5;
            } else {
                nl = bits(5) + 257; nd = bits(5) + 1;
                int nc = bits(4) + 4;
                uint8_t cl[19] = {};
                for (int i = 0; i < nc; i++) cl[order[i]] = uint8_t(bits(3));
                Huff ch; build(ch, cl, 19);
                for (int i = 0; i < nl + nd;) {
                    int s = decode(ch);
                    if (s < 16) { len[i++] = uint8_t(s); continue; }
                    if (s == 16 && i == 0) throw std::runtime_error("bad repeat");
                    uint8_t v = s == 16 ? len[i - 1] : 0;
                    int r = s == 16 ? 3 + bits(2) : s == 17 ? 3 + bits(3) : 11 + bits(7);
                    if (i + r > nl + nd) throw std::runtime_error("bad repeat");
                    while (r--) len[i++] = v;
                }
            }
            Huff lit, dist; build(lit, len, nl); build(dist, len + nl, nd);
            for (;;) {
                int s = decode(lit);
                if (s == 256) break;
                if (s < 256) { out.push_back(uint8_t(s)); }
                else {
                    s -= 257; if (s >= 29) throw std::runtime_error("bad length");
                    int n = lb[s] + bits(le[s]);
                    int d = decode(dist); if (d >= 30) throw std::runtime_error("bad distance");
                    size_t back = db[d] + bits(d < 4 ? 0 : d / 2 - 1);
                    if (back > out.size()) throw std::runtime_error("bad distance");
                    while (n--) out.push_back(out[out.size() - back]);
                }
                if (out.size() > expected) throw std::runtime_error("size mismatch");
            }
        } while (!last);
        if (out.size() != expected) throw std::runtime_error("size mismatch");
        return out;
    }
};

// ---- ZIP ----
inline uint32_t rd16(const uint8_t* p) { return p[0] | p[1] << 8; }
inline uint32_t rd32(const uint8_t* p) { return rd16(p) | rd16(p + 2) << 16; }

struct Entry { uint32_t method, csize, usize, offset; };

struct Zip {
    std::ifstream f;
    std::map<std::string, Entry> files;
    Bytes at(uint64_t off, size_t n) {
        Bytes b(n); f.clear(); f.seekg(off);
        if (!f.read(reinterpret_cast<char*>(b.data()), n)) throw std::runtime_error("read failed");
        return b;
    }
    explicit Zip(const fs::path& p) : f(p, std::ios::binary) {
        if (!f) throw std::runtime_error("cannot open");
        uint64_t size = fs::file_size(p);
        if (size >= 4 && std::memcmp(at(0, 4).data(), "SCS#", 4) == 0)
            throw std::runtime_error("HashFS archive, not supported yet");
        size_t tail = size_t(std::min<uint64_t>(size, 65557));
        Bytes t = at(size - tail, tail);
        for (size_t i = tail < 22 ? 0 : tail - 21; i-- > 0;) {
            if (rd32(&t[i]) != 0x06054b50) continue;
            uint32_t n = rd16(&t[i + 10]);
            Bytes cd = at(rd32(&t[i + 16]), rd32(&t[i + 12]));
            size_t q = 0;
            while (n-- && q + 46 <= cd.size() && rd32(&cd[q]) == 0x02014b50) {
                size_t nl = rd16(&cd[q + 28]);
                if (q + 46 + nl > cd.size()) break;
                files[std::string(reinterpret_cast<char*>(&cd[q + 46]), nl)] =
                    {rd16(&cd[q + 10]), rd32(&cd[q + 20]), rd32(&cd[q + 24]), rd32(&cd[q + 42])};
                q += 46 + nl + rd16(&cd[q + 30]) + rd16(&cd[q + 32]);
            }
            return;
        }
        throw std::runtime_error("not a ZIP archive");
    }
    Bytes read(const Entry& e) {
        if (e.usize > (256u << 20)) throw std::runtime_error("entry too large");
        Bytes h = at(e.offset, 30);
        Bytes c = at(uint64_t(e.offset) + 30 + rd16(&h[26]) + rd16(&h[28]), e.csize);
        if (e.method == 0) return c;
        if (e.method == 8) return Inflater{c}.run(e.usize);
        throw std::runtime_error("unsupported compression");
    }
};

// ---- DDS ----
// DXGI formats reduced to their "typeless family"; 0 means unsupported.
inline uint32_t family(uint32_t f) {
    if (f >= 70 && f <= 84) return 70 + (f - 70) / 3 * 3;
    if (f >= 94 && f <= 99) return 94 + (f - 94) / 3 * 3;
    if (f >= 27 && f <= 29) return 27;
    if (f == 87 || f == 90 || f == 91) return 90;
    if (f == 88 || f == 92 || f == 93) return 92;
    return 0;
}
inline bool is_bc(uint32_t fam) { return (fam >= 70 && fam <= 82) || fam == 94 || fam == 97; }
inline uint32_t row_bytes(uint32_t fam, uint32_t w) {
    return is_bc(fam) ? (w + 3) / 4 * (fam == 70 || fam == 79 ? 8 : 16) : w * 4;
}
inline uint32_t row_count(uint32_t fam, uint32_t h) { return is_bc(fam) ? (h + 3) / 4 : h; }

struct Mip { uint32_t w, h, pitch; size_t offset; };
struct Dds { uint32_t fam = 0; Bytes data; std::vector<Mip> mips; };

inline bool parse_dds(Bytes d, Dds& out) {
    if (d.size() < 128 || std::memcmp(d.data(), "DDS ", 4) || (rd32(&d[112]) & 0x200200)) return false;
    uint32_t h = rd32(&d[12]), w = rd32(&d[16]), n = std::max(1u, rd32(&d[28]));
    uint32_t fmt = 0; size_t off = 128;
    if (rd32(&d[80]) & 4) {
        std::string cc(reinterpret_cast<char*>(&d[84]), 4);
        if (cc == "DX10") {
            if (d.size() < 148 || rd32(&d[140]) != 1) return false;
            fmt = rd32(&d[128]); off = 148;
        } else if (cc == "DXT1") fmt = 71;
        else if (cc == "DXT3") fmt = 74;
        else if (cc == "DXT5") fmt = 77;
        else if (cc == "ATI1" || cc == "BC4U") fmt = 80;
        else if (cc == "ATI2" || cc == "BC5U") fmt = 83;
    } else if (rd32(&d[88]) == 32) {
        fmt = rd32(&d[92]) == 0xff ? 28 : rd32(&d[104]) ? 87 : 88;
    }
    out.fam = family(fmt);
    if (!out.fam || !w || !h || w > 16384 || h > 16384 || n > 15) return false;
    for (uint32_t i = 0; i < n; i++) {
        Mip m{std::max(1u, w >> i), std::max(1u, h >> i), 0, off};
        m.pitch = row_bytes(out.fam, m.w);
        off += size_t(m.pitch) * row_count(out.fam, m.h);
        if (off > d.size()) return false;
        out.mips.push_back(m);
    }
    out.data = std::move(d);
    return true;
}

// FNV-1a over format family, size and pixel rows.
inline uint64_t fingerprint(uint32_t fam, uint32_t w, uint32_t h, const uint8_t* p, size_t pitch) {
    uint64_t x = 14695981039346656037ull;
    auto add = [&](const void* v, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(v);
        while (n--) x = (x ^ *b++) * 1099511628211ull;
    };
    add(&fam, 4); add(&w, 4); add(&h, 4);
    for (uint32_t r = 0; r < row_count(fam, h); r++) add(p + r * pitch, row_bytes(fam, w));
    return x;
}
}
