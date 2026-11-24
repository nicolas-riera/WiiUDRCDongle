// Loader for the Wii U Menu's floating background icons (3D models + skeletal animation).
// Reads the user's own system dump at runtime: Men2.pack (SARC) -> Common/Model/FloatIcon00.szs
// (Yaz0 + SARC) -> gsys.bfres (FRES v3, big-endian). No Nintendo data is embedded in the app.
//
// Supported content: rigid shapes (one bone per shape, no skinning), GX2 triangle lists, FSKA curves
// (cubic / linear / step; float, int16 or int8 keys) animating Euler/quaternion bone transforms.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ui {

// The file of a SARC archive (Yaz0-compressed or not) whose name ends with
// `suffix`; empty if there is none or the archive is damaged.
std::vector<uint8_t> ArchiveFile(std::vector<uint8_t> archive, const char* suffix);

struct FloatIconMesh {
    std::string name;            // e.g. "BKey"
    std::vector<float> pos;      // xyz per vertex, in the bone's local space
    std::vector<float> nrm;      // xyz per vertex (unit, bone-local; transform with the mesh world matrix and renormalize)
    std::vector<uint32_t> idx;   // triangle list (3 indices per triangle); winding as authored (renderer picks the cull mode)
    int bone = -1;               // rigid binding: the bone whose world matrix places this mesh
};

struct FloatIconBone {
    std::string name;
    int parent = -1;
};

class FloatIcons {
public:
    // Reads Men2.pack from the dump and parses everything. On failure returns false and fills *err (if non-null).
    bool Load(const std::wstring& packPath, std::string* err);

    const std::vector<FloatIconMesh>& meshes() const { return meshes_; }
    const std::vector<FloatIconBone>& bones() const { return boneInfo_; }
    int frameCount() const { return frames_; }        // animation length in frames (10000 in the Wii U Menu)
    bool loops() const { return loop_; }
    static constexpr float kFramesPerSecond = 60.0f;  // not stored in FRES v3; Wii U animations run at 60 fps

    // World matrix of every mesh at `frame` (looping animations wrap, others clamp).
    // Matrices are COLUMN-MAJOR (element [col*4 + row]); transform column vectors: p' = M * p
    // (translation in elements 12..14). Same coordinate system as the dump (Y up, right-handed).
    void Pose(float frame, std::vector<std::array<float, 16>>& meshWorld) const;

    // World matrix of every bone at `frame` (same convention as Pose).
    void BonePose(float frame, std::vector<std::array<float, 16>>& boneWorld) const;

    // Axis-aligned bounds of all meshes in the pose at frame 0.
    void BoundsAtRest(float mn[3], float mx[3]) const;
    // Same, but accumulated over `samples` poses spread across the whole loop (use it to frame the camera).
    void BoundsOverLoop(int samples, float mn[3], float mx[3]) const;

    // Names of the bones that have animation curves, with one "rotX"/"posY"... entry per curve (for logging).
    std::vector<std::string> AnimatedChannels() const;

private:
    struct Curve {
        int target = 0;  // byte offset in the FSKL bone record: 0x14 scale, 0x20 rotation, 0x30 translation
        int curveType = 0;
        std::vector<float> frames;
        std::vector<float> keys;  // nkeys * coefPerKey
        int coefPerKey = 4;
    };
    struct BoneAnim {
        int bone = -1;
        bool hasScale = false, hasRot = false, hasPos = false;
        float scale[3] = {1, 1, 1}, rot[4] = {0, 0, 0, 1}, pos[3] = {0, 0, 0};
        std::vector<Curve> curves;
    };
    struct BoneBind {
        float scale[3], rot[4], pos[3];
    };

    static float EvalCurve(const Curve& c, float frame);

    std::vector<FloatIconMesh> meshes_;
    std::vector<FloatIconBone> boneInfo_;
    std::vector<BoneBind> bind_;
    std::vector<BoneAnim> anims_;
    bool euler_ = true;
    int frames_ = 0;
    bool loop_ = false;
};

}  // namespace ui
