#include "float_icons.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace ui {
namespace {

using Mat4 = std::array<float, 16>;

struct ParseError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] void Fail(const std::string& m) { throw ParseError(m); }

// Bounds-checked big/little-endian reader over a byte span.
class Reader {
public:
    Reader(const uint8_t* d, size_t n, bool big = true) : d_(d), n_(n), big_(big) {}
    size_t size() const { return n_; }
    const uint8_t* data() const { return d_; }
    void Check(size_t o, size_t len) const {
        if (o > n_ || len > n_ - o) Fail("read out of bounds");
    }
    uint8_t u8(size_t o) const { Check(o, 1); return d_[o]; }
    uint16_t u16(size_t o) const {
        Check(o, 2);
        return big_ ? uint16_t(d_[o] << 8 | d_[o + 1]) : uint16_t(d_[o + 1] << 8 | d_[o]);
    }
    uint32_t u32(size_t o) const {
        Check(o, 4);
        return big_ ? (uint32_t(d_[o]) << 24 | uint32_t(d_[o + 1]) << 16 | uint32_t(d_[o + 2]) << 8 | d_[o + 3])
                    : (uint32_t(d_[o + 3]) << 24 | uint32_t(d_[o + 2]) << 16 | uint32_t(d_[o + 1]) << 8 | d_[o]);
    }
    int16_t s16(size_t o) const { return int16_t(u16(o)); }
    int32_t s32(size_t o) const { return int32_t(u32(o)); }
    float f32(size_t o) const {
        uint32_t v = u32(o);
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }
    // Offset stored relative to the field that holds it (0 = null).
    size_t rel(size_t o) const {
        int32_t v = s32(o);
        if (v == 0) return 0;
        int64_t t = int64_t(o) + v;
        if (t < 0 || size_t(t) > n_) Fail("relative offset out of bounds");
        return size_t(t);
    }
    std::string str(size_t o) const {
        if (!o) return {};
        Check(o, 1);
        size_t e = o;
        while (e < n_ && d_[e]) e++;
        if (e >= n_) Fail("unterminated string");
        return std::string(reinterpret_cast<const char*>(d_ + o), e - o);
    }
    // Index group: returns (name, data offset) pairs.
    std::vector<std::pair<std::string, size_t>> group(size_t o) const {
        std::vector<std::pair<std::string, size_t>> out;
        if (!o) return out;
        uint32_t n = u32(o + 4);
        if (n > 4096) Fail("index group too large");
        for (uint32_t k = 1; k <= n; k++) {
            size_t e = o + 8 + 16 * size_t(k);
            out.emplace_back(str(rel(e + 8)), rel(e + 12));
        }
        return out;
    }

private:
    const uint8_t* d_;
    size_t n_;
    bool big_;
};

constexpr size_t kMaxFile = 256u << 20;

std::vector<uint8_t> ReadFile(const std::wstring& path) {
    FILE* f = nullptr;
#ifdef _WIN32
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0) f = nullptr;
#else
    std::string p(path.begin(), path.end());
    f = std::fopen(p.c_str(), "rb");
#endif
    if (!f) Fail("cannot open file");
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0 || size_t(sz) > kMaxFile) {
        std::fclose(f);
        Fail("bad file size");
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    size_t got = std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    if (got != buf.size()) Fail("short read");
    return buf;
}

std::vector<uint8_t> Yaz0Decode(const uint8_t* d, size_t n) {
    Reader r(d, n);
    if (n < 16 || std::memcmp(d, "Yaz0", 4) != 0) Fail("not Yaz0");
    uint32_t outSize = r.u32(4);
    if (outSize > kMaxFile) Fail("Yaz0 output too large");
    std::vector<uint8_t> out;
    out.reserve(outSize);
    size_t i = 16;
    while (out.size() < outSize) {
        if (i >= n) Fail("Yaz0 truncated");
        uint8_t code = d[i++];
        for (int b = 0; b < 8 && out.size() < outSize; b++) {
            if (code & (0x80 >> b)) {
                if (i >= n) Fail("Yaz0 truncated");
                out.push_back(d[i++]);
            } else {
                if (i + 2 > n) Fail("Yaz0 truncated");
                uint8_t b1 = d[i], b2 = d[i + 1];
                i += 2;
                size_t dist = size_t((b1 & 0xF) << 8 | b2) + 1;
                size_t len = b1 >> 4;
                if (len == 0) {
                    if (i >= n) Fail("Yaz0 truncated");
                    len = size_t(d[i++]) + 0x12;
                } else {
                    len += 2;
                }
                if (dist > out.size()) Fail("Yaz0 bad back-reference");
                for (size_t k = 0; k < len && out.size() < outSize; k++) out.push_back(out[out.size() - dist]);
            }
        }
    }
    return out;
}

struct SarcFile {
    std::string name;
    size_t off = 0, len = 0;  // within the (decoded) SARC buffer
};

std::vector<SarcFile> SarcList(const std::vector<uint8_t>& buf) {
    if (buf.size() < 0x14 || std::memcmp(buf.data(), "SARC", 4) != 0) Fail("not a SARC archive");
    bool big = !(buf[6] == 0xFF && buf[7] == 0xFE);
    Reader r(buf.data(), buf.size(), big);
    size_t hdr = r.u16(4);
    size_t dataOff = r.u32(12);
    if (dataOff > buf.size()) Fail("SARC data offset out of bounds");
    if (std::memcmp(buf.data() + hdr, "SFAT", 4) != 0 && hdr + 4 <= buf.size()) Fail("SFAT missing");
    size_t cnt = r.u16(hdr + 6);
    size_t fnt = hdr + 12 + 16 * cnt;
    r.Check(hdr, 12 + 16 * cnt);
    if (fnt + 8 > buf.size() || std::memcmp(buf.data() + fnt, "SFNT", 4) != 0) Fail("SFNT missing");
    size_t names = fnt + 8;
    std::vector<SarcFile> out;
    for (size_t k = 0; k < cnt; k++) {
        size_t e = hdr + 12 + 16 * k;
        uint32_t attr = r.u32(e + 4), s = r.u32(e + 8), en = r.u32(e + 12);
        SarcFile f;
        if (attr & 0x01000000) f.name = r.str(names + size_t(attr & 0xFFFF) * 4);
        if (en < s || dataOff + en > buf.size()) Fail("SARC file range out of bounds");
        f.off = dataOff + s;
        f.len = en - s;
        out.push_back(std::move(f));
    }
    return out;
}

bool EndsWith(const std::string& s, const char* suf) {
    size_t n = std::strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

std::vector<uint8_t> SarcExtract(const std::vector<uint8_t>& buf, const char* suffix) {
    for (const auto& f : SarcList(buf)) {
        if (EndsWith(f.name, suffix)) return std::vector<uint8_t>(buf.begin() + f.off, buf.begin() + f.off + f.len);
    }
    Fail(std::string("file not found in archive: ") + suffix);
}

std::vector<uint8_t> MaybeYaz0(std::vector<uint8_t> b) {
    if (b.size() >= 4 && std::memcmp(b.data(), "Yaz0", 4) == 0) return Yaz0Decode(b.data(), b.size());
    return b;
}

// ---- GX2 vertex attribute decoding -------------------------------------------------------------

float DecodeHalf(uint16_t h) {
    int s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    float v;
    if (e == 0) v = std::ldexp(float(m), -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = std::ldexp(float(m | 0x400), e - 25);
    return s ? -v : v;
}

// Reads `n` components (float) of an attribute at byte `o`; returns false when the format is unsupported.
bool DecodeAttr(const Reader& r, uint32_t fmt, size_t o, float* out, int maxComp, int* nComp) {
    uint32_t layout = fmt & 0xFF, typ = fmt >> 8;
    auto norm = [&](uint32_t u, int bits) -> float {
        if (typ == 0) return float(u) / float((1u << bits) - 1);
        if (typ == 1) return float(u);
        int32_t s = int32_t(u);
        if (u >= (1u << (bits - 1))) s -= int32_t(1u << bits);
        if (typ == 2) return std::max(float(s) / float((1u << (bits - 1)) - 1), -1.0f);
        return float(s);
    };
    int n = 0;
    switch (layout) {
        case 0xA:  // 8_8_8_8
            n = 4;
            for (int c = 0; c < 4 && c < maxComp; c++) out[c] = norm(r.u8(o + c), 8);
            break;
        case 0x7:  // 16_16
            n = 2;
            for (int c = 0; c < 2 && c < maxComp; c++) out[c] = norm(r.u16(o + 2 * c), 16);
            break;
        case 0xE:  // 16_16_16_16
            n = 4;
            for (int c = 0; c < 4 && c < maxComp; c++)
                out[c] = typ == 8 ? DecodeHalf(r.u16(o + 2 * c)) : norm(r.u16(o + 2 * c), 16);
            break;
        case 0x11:  // 32_32_32
        case 0x13:  // 32_32_32_32
            if (typ != 8) return false;
            n = layout == 0x11 ? 3 : 4;
            for (int c = 0; c < n && c < maxComp; c++) out[c] = r.f32(o + 4 * c);
            break;
        case 0xC:  // 32_32
            if (typ != 8) return false;
            n = 2;
            for (int c = 0; c < 2 && c < maxComp; c++) out[c] = r.f32(o + 4 * c);
            break;
        case 0xB: {  // 10_10_10_2, first component in the top bits of the big-endian word
            n = 3;
            uint32_t v = r.u32(o);
            uint32_t comps[3] = {(v >> 22) & 0x3FF, (v >> 12) & 0x3FF, (v >> 2) & 0x3FF};
            for (int c = 0; c < 3 && c < maxComp; c++) out[c] = norm(comps[c], 10);
            break;
        }
        default:
            return false;
    }
    *nComp = n;
    return true;
}

// ---- matrices ----------------------------------------------------------------------------------

Mat4 Identity() {
    Mat4 m{};
    m[0] = m[5] = m[10] = m[15] = 1.0f;
    return m;
}

Mat4 Mul(const Mat4& a, const Mat4& b) {  // column-major a*b
    Mat4 o{};
    for (int c = 0; c < 4; c++)
        for (int rr = 0; rr < 4; rr++) {
            double s = 0;
            for (int k = 0; k < 4; k++) s += double(a[k * 4 + rr]) * double(b[c * 4 + k]);
            o[c * 4 + rr] = float(s);
        }
    return o;
}

// 3x3 rotation, row-major r[row][col]
void EulerXYZ(float x, float y, float z, double r[3][3]) {
    double cx = std::cos(x), sx = std::sin(x), cy = std::cos(y), sy = std::sin(y), cz = std::cos(z), sz = std::sin(z);
    // R = Rz * Ry * Rx
    r[0][0] = cz * cy;  r[0][1] = cz * sy * sx - sz * cx;  r[0][2] = cz * sy * cx + sz * sx;
    r[1][0] = sz * cy;  r[1][1] = sz * sy * sx + cz * cx;  r[1][2] = sz * sy * cx - cz * sx;
    r[2][0] = -sy;      r[2][1] = cy * sx;                 r[2][2] = cy * cx;
}

void QuatToMat(float x, float y, float z, float w, double r[3][3]) {
    double n = std::sqrt(double(x) * x + double(y) * y + double(z) * z + double(w) * w);
    if (n == 0) n = 1;
    double X = x / n, Y = y / n, Z = z / n, W = w / n;
    r[0][0] = 1 - 2 * (Y * Y + Z * Z);  r[0][1] = 2 * (X * Y - Z * W);      r[0][2] = 2 * (X * Z + Y * W);
    r[1][0] = 2 * (X * Y + Z * W);      r[1][1] = 1 - 2 * (X * X + Z * Z);  r[1][2] = 2 * (Y * Z - X * W);
    r[2][0] = 2 * (X * Z - Y * W);      r[2][1] = 2 * (Y * Z + X * W);      r[2][2] = 1 - 2 * (X * X + Y * Y);
}

}  // namespace

std::vector<uint8_t> ArchiveFile(std::vector<uint8_t> archive, const char* suffix) {
    try {
        return SarcExtract(MaybeYaz0(std::move(archive)), suffix);
    } catch (const std::exception&) {
        return {};
    }
}

// ---- loading -----------------------------------------------------------------------------------

bool FloatIcons::Load(const std::wstring& packPath, std::string* err) {
    meshes_.clear();
    boneInfo_.clear();
    bind_.clear();
    anims_.clear();
    frames_ = 0;
    loop_ = false;
    try {
        std::vector<uint8_t> pack = MaybeYaz0(ReadFile(packPath));
        std::vector<uint8_t> szs = MaybeYaz0(SarcExtract(pack, "FloatIcon00.szs"));
        std::vector<uint8_t> inner = SarcExtract(szs, ".bfres");
        const Reader r(inner.data(), inner.size());
        if (inner.size() < 0x60 || std::memcmp(inner.data(), "FRES", 4) != 0) Fail("not a BFRES file");
        if (inner[4] != 3) Fail("unsupported BFRES version (expected 3.x)");

        auto models = r.group(r.rel(0x20));
        if (models.empty()) Fail("no model in BFRES");
        size_t fmdl = models[0].second;
        size_t fskl = r.rel(fmdl + 0xC), fshpG = r.rel(fmdl + 0x14);
        if (!fskl || !fshpG) Fail("model without skeleton or shapes");

        // skeleton
        uint32_t sklFlags = r.u32(fskl + 4);
        euler_ = (sklFlags & 0x7000) == 0x1000;
        size_t nb = r.u16(fskl + 8);
        size_t barr = r.rel(fskl + 0x14);
        if (nb == 0 || nb > 1024 || !barr) Fail("bad skeleton");
        for (size_t i = 0; i < nb; i++) {
            size_t o = barr + 0x70 * i;
            FloatIconBone b;
            b.name = r.str(r.rel(o));
            b.parent = r.s16(o + 6);
            if (b.parent >= int(nb) || b.parent >= int(i)) Fail("bone parent order not supported");
            BoneBind bb{};
            for (int k = 0; k < 3; k++) bb.scale[k] = r.f32(o + 0x14 + 4 * k);
            for (int k = 0; k < 4; k++) bb.rot[k] = r.f32(o + 0x20 + 4 * k);
            for (int k = 0; k < 3; k++) bb.pos[k] = r.f32(o + 0x30 + 4 * k);
            boneInfo_.push_back(std::move(b));
            bind_.push_back(bb);
        }

        // shapes (rigid only)
        for (auto& [sname, o] : r.group(fshpG)) {
            FloatIconMesh m;
            size_t us = sname.find("__");
            m.name = us == std::string::npos ? sname : sname.substr(0, us);
            m.bone = r.u16(o + 0x10);
            if (m.bone >= int(nb)) Fail("shape bone out of range");
            if (r.u8(o + 0x16) != 0) Fail("skinned shapes are not supported");
            size_t fv = r.rel(o + 0x20), lod = r.rel(o + 0x24);
            if (!fv || !lod) Fail("shape without vertex buffer or LOD");
            uint32_t prim = r.u32(lod), ifmt = r.u32(lod + 4), icount = r.u32(lod + 8);
            if (prim != 4 || icount % 3 != 0 || icount > (1u << 24)) Fail("unsupported primitive type or index count");
            size_t ibuf = r.rel(lod + 0x14);
            size_t idata = ibuf ? r.rel(ibuf + 0x14) : 0;
            if (!idata) Fail("missing index data");
            size_t iw = (ifmt == 4 || ifmt == 0) ? 2 : (ifmt == 9 || ifmt == 1) ? 4 : 0;
            if (!iw) Fail("unsupported index format");
            r.Check(idata, iw * icount);

            uint32_t vcount = r.u32(fv + 8);
            if (vcount == 0 || vcount > (1u << 22)) Fail("bad vertex count");
            size_t nattr = r.u8(fv + 4);
            size_t aarr = r.rel(fv + 0x10), barr2 = r.rel(fv + 0x18);
            bool havePos = false, haveNrm = false;
            m.pos.assign(size_t(vcount) * 3, 0.0f);
            m.nrm.assign(size_t(vcount) * 3, 0.0f);
            for (size_t k = 0; k < nattr; k++) {
                size_t ao = aarr + 12 * k;
                std::string an = r.str(r.rel(ao));
                if (an != "_p0" && an != "_n0") continue;
                size_t bufi = r.u8(ao + 4), off = r.u16(ao + 6);
                uint32_t fmt = r.u32(ao + 8);
                size_t bo = barr2 + 0x18 * bufi;
                size_t stride = r.u16(bo + 0xC), data = r.rel(bo + 0x14);
                if (!data || stride == 0) Fail("bad vertex buffer");
                r.Check(data, stride * size_t(vcount));
                float* dst = (an == "_p0" ? m.pos : m.nrm).data();
                for (uint32_t v = 0; v < vcount; v++) {
                    float t[4] = {0, 0, 0, 0};
                    int nc = 0;
                    if (!DecodeAttr(r, fmt, data + stride * v + off, t, 3, &nc) || nc < 3) Fail("unsupported attribute format for " + an);
                    for (int c = 0; c < 3; c++) dst[3 * v + c] = t[c];
                    if (an == "_n0") {
                        float l = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                        if (l > 1e-6f) for (int c = 0; c < 3; c++) dst[3 * v + c] /= l;
                    }
                }
                (an == "_p0" ? havePos : haveNrm) = true;
            }
            if (!havePos) Fail("shape without positions");
            m.idx.resize(icount);
            for (uint32_t i = 0; i < icount; i++) {
                uint32_t v = iw == 2 ? r.u16(idata + 2 * i) : r.u32(idata + 4 * i);
                if (v >= vcount) Fail("index out of range");
                m.idx[i] = v;
            }
            if (!haveNrm) {  // smooth normals from the geometry
                for (size_t t = 0; t + 2 < m.idx.size(); t += 3) {
                    const float* p0 = &m.pos[3 * size_t(m.idx[t])];
                    const float* p1 = &m.pos[3 * size_t(m.idx[t + 1])];
                    const float* p2 = &m.pos[3 * size_t(m.idx[t + 2])];
                    float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
                    float e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
                    float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                    for (int j = 0; j < 3; j++)
                        for (int c = 0; c < 3; c++) m.nrm[3 * size_t(m.idx[t + j]) + c] += n[c];
                }
                for (uint32_t v = 0; v < vcount; v++) {
                    float* n = &m.nrm[3 * size_t(v)];
                    float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    if (l > 1e-12f) for (int c = 0; c < 3; c++) n[c] /= l;
                    else n[1] = 1;
                }
            }
            meshes_.push_back(std::move(m));
        }
        if (meshes_.empty()) Fail("no shapes");

        // skeletal animation
        auto skas = r.group(r.rel(0x28));
        if (!skas.empty()) {
            size_t a = skas[0].second;
            uint32_t aflags = r.u32(a + 0xC);
            loop_ = (aflags & 4) != 0;
            frames_ = r.u16(a + 0x10);
            size_t nba = r.u16(a + 0x12);
            size_t ba = r.rel(a + 0x20);
            if (nba > 1024 || (nba && !ba)) Fail("bad animation");
            for (size_t i = 0; i < nba; i++) {
                size_t bo = ba + 0x18 * i;
                BoneAnim an;
                uint32_t flags = r.u32(bo);
                std::string bname = r.str(r.rel(bo + 4));
                for (size_t b = 0; b < nb; b++)
                    if (boneInfo_[b].name == bname) { an.bone = int(b); break; }
                if (an.bone < 0) continue;
                size_t ncur = r.u8(bo + 0xA), cur = r.rel(bo + 0x10), base = r.rel(bo + 0x14);
                if (base) {
                    size_t p = base;
                    if (flags & 0x08) { for (int k = 0; k < 3; k++) an.scale[k] = r.f32(p + 4 * k); an.hasScale = true; p += 12; }
                    if (flags & 0x10) { for (int k = 0; k < 4; k++) an.rot[k] = r.f32(p + 4 * k); an.hasRot = true; p += 16; }
                    if (flags & 0x20) { for (int k = 0; k < 3; k++) an.pos[k] = r.f32(p + 4 * k); an.hasPos = true; p += 12; }
                }
                if (ncur && !cur) Fail("bone animation without curves");
                for (size_t c = 0; c < ncur; c++) {
                    size_t co = cur + 0x20 * c;
                    Curve cv;
                    uint32_t fl = r.u16(co);
                    uint32_t nk = r.u16(co + 2);
                    uint32_t frameType = fl & 3, keyType = (fl >> 2) & 3;
                    cv.curveType = int((fl >> 4) & 7);
                    cv.target = int(r.u32(co + 4));
                    float scale = r.f32(co + 0x10), offset = r.f32(co + 0x14);
                    size_t fo = r.rel(co + 0x18), ko = r.rel(co + 0x1C);
                    if (nk == 0 || !fo || !ko) continue;
                    if (cv.curveType != 0 && cv.curveType != 1 && cv.curveType != 4) Fail("unsupported curve type");
                    if (frameType > 2 || keyType > 2) Fail("unsupported curve data type");
                    cv.coefPerKey = cv.curveType == 0 ? 4 : cv.curveType == 1 ? 2 : 1;
                    cv.frames.resize(nk);
                    for (uint32_t k = 0; k < nk; k++)
                        cv.frames[k] = frameType == 0 ? r.f32(fo + 4 * k)
                                       : frameType == 1 ? float(r.u16(fo + 2 * k)) / 32.0f
                                                        : float(r.u8(fo + k));
                    cv.keys.resize(size_t(nk) * cv.coefPerKey);
                    for (size_t k = 0; k < cv.keys.size(); k++) {
                        float v = keyType == 0 ? r.f32(ko + 4 * k)
                                  : keyType == 1 ? float(r.s16(ko + 2 * k)) * scale
                                                 : float(int8_t(r.u8(ko + k))) * scale;
                        if (keyType != 0 && k % size_t(cv.coefPerKey) == 0) v += offset;
                        cv.keys[k] = v;
                    }
                    for (uint32_t k = 1; k < nk; k++)
                        if (cv.frames[k] < cv.frames[k - 1]) Fail("curve frames not sorted");
                    an.curves.push_back(std::move(cv));
                }
                anims_.push_back(std::move(an));
            }
        }
    } catch (const std::exception& e) {
        if (err) *err = e.what();
        meshes_.clear();
        boneInfo_.clear();
        bind_.clear();
        anims_.clear();
        frames_ = 0;
        return false;
    }
    return true;
}

// ---- animation / pose --------------------------------------------------------------------------

float FloatIcons::EvalCurve(const Curve& c, float f) {
    const auto& fr = c.frames;
    const size_t n = fr.size();
    const size_t cp = size_t(c.coefPerKey);
    if (n == 0) return 0;
    if (f <= fr[0]) return c.keys[0];
    if (f >= fr[n - 1]) return c.keys[(n - 1) * cp];
    size_t i = size_t(std::upper_bound(fr.begin(), fr.end(), f) - fr.begin()) - 1;
    float span = fr[i + 1] - fr[i];
    float t = span > 0 ? (f - fr[i]) / span : 0.0f;
    const float* k = &c.keys[i * cp];
    if (c.curveType == 0) return ((k[3] * t + k[2]) * t + k[1]) * t + k[0];
    if (c.curveType == 1) return k[0] + k[1] * t;
    return k[0];
}

void FloatIcons::BonePose(float frame, std::vector<std::array<float, 16>>& out) const {
    const size_t nb = bind_.size();
    out.assign(nb, Identity());
    if (nb == 0) return;
    if (frames_ > 0) {
        if (loop_) {
            frame = std::fmod(frame, float(frames_));
            if (frame < 0) frame += float(frames_);
        } else {
            frame = std::clamp(frame, 0.0f, float(frames_));
        }
    }
    struct Local { float s[3], r[4], t[3]; };
    std::vector<Local> loc(nb);
    for (size_t i = 0; i < nb; i++) {
        std::memcpy(loc[i].s, bind_[i].scale, 12);
        std::memcpy(loc[i].r, bind_[i].rot, 16);
        std::memcpy(loc[i].t, bind_[i].pos, 12);
    }
    for (const auto& a : anims_) {
        Local& l = loc[size_t(a.bone)];
        if (a.hasScale) std::memcpy(l.s, a.scale, 12);
        if (a.hasRot) std::memcpy(l.r, a.rot, 16);
        if (a.hasPos) std::memcpy(l.t, a.pos, 12);
        for (const auto& c : a.curves) {
            float v = EvalCurve(c, frame);
            int t = c.target;
            if (t >= 0x14 && t < 0x20) l.s[(t - 0x14) / 4] = v;
            else if (t >= 0x20 && t < 0x30) l.r[(t - 0x20) / 4] = v;
            else if (t >= 0x30 && t < 0x3C) l.t[(t - 0x30) / 4] = v;
        }
    }
    for (size_t i = 0; i < nb; i++) {
        double R[3][3];
        if (euler_) EulerXYZ(loc[i].r[0], loc[i].r[1], loc[i].r[2], R);
        else QuatToMat(loc[i].r[0], loc[i].r[1], loc[i].r[2], loc[i].r[3], R);
        Mat4 L = Identity();
        for (int c = 0; c < 3; c++)
            for (int rr = 0; rr < 3; rr++) L[c * 4 + rr] = float(R[rr][c] * loc[i].s[c]);
        for (int k = 0; k < 3; k++) L[12 + k] = loc[i].t[k];
        int p = boneInfo_[i].parent;
        out[i] = p >= 0 ? Mul(out[size_t(p)], L) : L;  // parents precede children (checked at load)
    }
}

void FloatIcons::Pose(float frame, std::vector<std::array<float, 16>>& meshWorld) const {
    std::vector<std::array<float, 16>> bw;
    BonePose(frame, bw);
    meshWorld.resize(meshes_.size());
    for (size_t i = 0; i < meshes_.size(); i++) meshWorld[i] = bw[size_t(meshes_[i].bone)];
}

namespace {
void Accumulate(const std::vector<FloatIconMesh>& meshes, const std::vector<Mat4>& world, float mn[3], float mx[3]) {
    for (size_t m = 0; m < meshes.size(); m++) {
        const Mat4& M = world[m];
        const auto& p = meshes[m].pos;
        for (size_t v = 0; v + 2 < p.size(); v += 3) {
            for (int r = 0; r < 3; r++) {
                float w = M[r] * p[v] + M[4 + r] * p[v + 1] + M[8 + r] * p[v + 2] + M[12 + r];
                mn[r] = std::min(mn[r], w);
                mx[r] = std::max(mx[r], w);
            }
        }
    }
}
}  // namespace

void FloatIcons::BoundsAtRest(float mn[3], float mx[3]) const {
    for (int k = 0; k < 3; k++) { mn[k] = 1e30f; mx[k] = -1e30f; }
    std::vector<Mat4> w;
    Pose(0.0f, w);
    Accumulate(meshes_, w, mn, mx);
}

void FloatIcons::BoundsOverLoop(int samples, float mn[3], float mx[3]) const {
    for (int k = 0; k < 3; k++) { mn[k] = 1e30f; mx[k] = -1e30f; }
    samples = std::max(samples, 1);
    std::vector<Mat4> w;
    for (int s = 0; s < samples; s++) {
        Pose(float(frames_) * float(s) / float(samples), w);
        Accumulate(meshes_, w, mn, mx);
    }
}

std::vector<std::string> FloatIcons::AnimatedChannels() const {
    std::vector<std::string> out;
    for (const auto& a : anims_)
        for (const auto& c : a.curves) {
            int t = c.target;
            const char* grp = t < 0x20 ? "scale" : t < 0x30 ? "rot" : "pos";
            int k = t < 0x20 ? (t - 0x14) / 4 : t < 0x30 ? (t - 0x20) / 4 : (t - 0x30) / 4;
            out.push_back(boneInfo_[size_t(a.bone)].name + "." + grp + "XYZW"[k & 3]);
        }
    return out;
}

}  // namespace ui
