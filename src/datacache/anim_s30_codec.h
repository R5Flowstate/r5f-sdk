//=============================================================================//
//
// Purpose: S30 (aseq v13) curve-RLE animation decode,
//          producing the same per-bone pose as the S30 client for one anim at
//          one cycle. Self-contained so offline tools can link it as-is.
//
//=============================================================================//
#ifndef ANIM_S30_CODEC_H
#define ANIM_S30_CODEC_H

#include <cstdint>
#include <cstddef>

namespace AnimS30
{
	constexpr int ANIM_DELTA     = 0x4;
	constexpr int ANIM_VALID     = 0x20000;
	constexpr int ANIM_DATAPOINT = 0x200000;
	constexpr int ANIM_CURVES    = 0x1000000; // section starts with an int curve-data offset

	constexpr uint32_t BONE_NO_INTERP = 0x40000000; // rig bone flag: never interpolate between frames
	constexpr int MAX_RIG_BONES = 256;

	struct Vec3_t { float x, y, z; };
	struct Quat_t { float x, y, z, w; };

	// Rig base pose, indexed by anim bone.
	struct Rig_t
	{
		int numBones;
		const Vec3_t* pos;
		const Quat_t* quat;
		const Vec3_t* rot;
		const uint32_t* flags;
	};

	struct NoInterpRange_t
	{
		uint32_t firstFrame;
		uint32_t lastFrame;         // 0 = open ended
		const float* boneWeights;   // [rig numBones] or null
	};

	struct Anim_t
	{
		int flags;
		int numFrames;
		int sectionFrames;
		int stallFrames;

		const uint8_t* data;        // section 0 base
		uint32_t dataSize;
		const int32_t* sectionTable;
		uint32_t numSections;       // entries in sectionTable
		const uint8_t* extn;        // negative table entries address this block
		uint32_t extnSize;

		const NoInterpRange_t* noInterp;
		uint32_t numNoInterp;
	};

	// Output arrays are indexed by model bone.
	struct BoneSet_t
	{
		const int* animToModel;     // [rig numBones], < 0 = not in model
		const int* modelToAnim;     // [model bones], < 0 = not in rig
		const uint8_t* list;        // model bones to fill
		int count;
		const uint32_t* mask;       // model bone bit mask
	};

	struct Pose_t
	{
		Vec3_t* pos;
		Quat_t* q;
		Vec3_t* scale;
	};

	// Returns false when the anim data walks out of its bounds; the pose is
	// then incomplete and the caller must fall back.
	bool CalcAnimation(const Rig_t& rig, const Anim_t& anim, float cycle,
		const BoneSet_t& bones, const Pose_t& pose);
}

#endif // ANIM_S30_CODEC_H
