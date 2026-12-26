//=============================================================================//
//
// Purpose: S30 (aseq v13) animation decode. See anim_s30_codec.h.
//
// Bit parity with the S30 client depends on evaluating every float expression
// in the same order with the same SSE approximations (rsqrtps/rcpps plus one
// Newton step), so this TU must never be compiled with contraction or
// reassociation.
//
//=============================================================================//
#include "anim_s30_codec.h"

#include <cmath>
#include <cstring>
#include <emmintrin.h>

#pragma float_control(precise, on, push)
#pragma fp_contract(off)

namespace AnimS30
{
//-----------------------------------------------------------------------------
// Bounds-checked byte access: every read is validated against the region
// that holds the current section.
//-----------------------------------------------------------------------------
struct Region_t
{
	const uint8_t* begin;
	const uint8_t* end;
	mutable bool bad;

	bool Has(const uint8_t* p, size_t n) const
	{
		if (p < begin || p > end || static_cast<size_t>(end - p) < n)
		{
			bad = true;
			return false;
		}
		return true;
	}
};

static inline int16_t RdI16(const uint8_t* p) { int16_t v; memcpy(&v, p, 2); return v; }
static inline uint16_t RdU16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t RdU32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t RdU64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline float AsFloat(uint32_t n) { float f; memcpy(&f, &n, 4); return f; }

static constexpr float ROT_SCALE   = 0.00019175345f;  // 0x3949116D
static constexpr float SCALE_SCALE = 0.0030518509f;
static constexpr float QUAT64_STEP = 9.5367386e-07f;  // 0x357FFFF8

//-----------------------------------------------------------------------------
// Curve blocks: {u8 type, u8 frames, i16 base, ...}. Types 0 (raw i16 per
// frame) and 1 (base + i8 delta per frame) are literal; types 2..19 are a
// polynomial of degree (type-2)%6 in the normalized frame plus an optional
// 2 or 4 bit residual per frame.
//-----------------------------------------------------------------------------
static const uint8_t s_blockShape[20][3] =
{
	{ 1, 15, 16 }, { 2, 7, 8 },
	{ 2, 15, 0 }, { 3, 15, 0 }, { 4, 15, 0 }, { 5, 15, 0 }, { 6, 15, 0 }, { 7, 15, 0 },
	{ 2, 15, 2 }, { 3, 15, 2 }, { 4, 15, 2 }, { 5, 15, 2 }, { 6, 15, 2 }, { 7, 15, 2 },
	{ 2, 15, 4 }, { 3, 15, 4 }, { 4, 15, 4 }, { 5, 15, 4 }, { 6, 15, 4 }, { 7, 15, 4 },
};
static const int   s_residualBits[3] = { 0, 2, 4 };
static const float s_residualBias[3] = { 0.0f, 3.0f, 15.0f };

static int Curve_BlockBytes(const Region_t& r, const uint8_t* blk)
{
	if (!r.Has(blk, 2) || blk[0] >= 20)
	{
		r.bad = true;
		return 0;
	}
	const uint8_t* shape = s_blockShape[blk[0]];
	const int words = shape[0] + (shape[1] + blk[1] * shape[2]) / 16;
	return r.Has(blk, 2 * words) ? 2 * words : 0;
}

// Steps over whole blocks until frame k lies inside blk.
static const uint8_t* Curve_Seek(const Region_t& r, const uint8_t* blk, int& k)
{
	if (!Curve_BlockBytes(r, blk))
		return nullptr;
	int n = blk[1];
	int safety = 0;
	while (k >= n)
	{
		k -= n;
		blk += Curve_BlockBytes(r, blk);
		if (r.bad || !Curve_BlockBytes(r, blk) || ++safety > 4096)
			return nullptr;
		n = blk[1];
	}
	return blk;
}

static float Curve_Residual(const uint8_t* blk, int deg, int bits, int k)
{
	const int bitPos = k * bits;
	const int word = RdI16(blk + 2 * deg + 4 + 2 * (bitPos / 16)) >> (bitPos % 16);
	return static_cast<float>(2 * static_cast<uint16_t>(((1 << bits) - 1) & word));
}

static float Curve_Poly(const uint8_t* blk, int k, int deg)
{
	const float inv = 1.0f / static_cast<float>(blk[1] - 1);
	const float u = static_cast<float>(k) * inv;
	float acc = static_cast<float>(RdI16(blk + 2));
	float pw = 1.0f;
	for (int j = 1; j <= deg; ++j)
	{
		pw = pw * u;
		acc = acc + static_cast<float>(RdI16(blk + 2 + 2 * j)) * pw;
	}
	return acc;
}

// Value at frame k of a block that holds it. bTrunc16: the single-frame form
// sums type-1 deltas in 16 bits, the next-frame form of a pair does not.
static float Curve_Eval(const uint8_t* blk, int k, float scale, bool bTrunc16 = true)
{
	const int type = blk[0];
	if (type == 0)
		return static_cast<float>(RdI16(blk + 2 + 2 * k)) * scale;

	if (type == 1)
	{
		const int16_t base = RdI16(blk + 2);
		if (!bTrunc16)
			return static_cast<float>(base + static_cast<int8_t>(blk[k + 3])) * scale;
		int16_t v = base;
		if (k > 0)
			v = static_cast<int16_t>(v + static_cast<int8_t>(blk[k + 3]));
		return static_cast<float>(v) * scale;
	}

	const int deg = (type - 2) % 6;
	const int mode = (type - 2) / 6;
	float acc = Curve_Poly(blk, k, deg);
	if (mode)
		acc = Curve_Residual(blk, deg, s_residualBits[mode], k) + (acc - s_residualBias[mode]);
	return acc * scale;
}

static bool Curve_Value(const Region_t& r, const uint8_t* track, int k, float scale, float& out)
{
	const uint8_t* blk = Curve_Seek(r, track, k);
	if (!blk)
		return false;
	out = Curve_Eval(blk, k, scale);
	return true;
}

// Values at frames k and k+1; the second comes from the next block when k is
// the last frame of its block.
static bool Curve_Pair(const Region_t& r, const uint8_t* track, int k, float scale, float& a, float& b)
{
	const uint8_t* blk = Curve_Seek(r, track, k);
	if (!blk)
		return false;

	if (k >= blk[1] - 1)
	{
		a = Curve_Eval(blk, k, scale);
		const uint8_t* next = blk + Curve_BlockBytes(r, blk);
		if (r.bad || !Curve_BlockBytes(r, next))
			return false;
		b = Curve_Eval(next, 0, scale);
		return true;
	}

	if (blk[0] == 0 || blk[0] == 1)
	{
		a = Curve_Eval(blk, k, scale);
		b = Curve_Eval(blk, k + 1, scale, false);
		return true;
	}

	const int deg = (blk[0] - 2) % 6;
	const int mode = (blk[0] - 2) / 6;
	float accA = Curve_Poly(blk, k, deg);
	float accB = Curve_Poly(blk, k + 1, deg);
	if (mode)
	{
		const int bits = s_residualBits[mode];
		accA = Curve_Residual(blk, deg, bits, k) + (accA - s_residualBias[mode]);
		accB = Curve_Residual(blk, deg, bits, k + 1) + (accB - s_residualBias[mode]);
	}
	a = accA * scale;
	b = accB * scale;
	return true;
}

//-----------------------------------------------------------------------------
// SIMD helpers
//-----------------------------------------------------------------------------
static inline __m128 Splat(__m128 v, int lane)
{
	switch (lane)
	{
	case 0: return _mm_shuffle_ps(v, v, 0x00);
	case 1: return _mm_shuffle_ps(v, v, 0x55);
	case 2: return _mm_shuffle_ps(v, v, 0xAA);
	default: return _mm_shuffle_ps(v, v, 0xFF);
	}
}

// (z+w)+(x+y) in every lane.
static inline __m128 Dot4(__m128 a, __m128 b)
{
	const __m128 m = _mm_mul_ps(a, b);
	const __m128 s = _mm_add_ps(_mm_shuffle_ps(m, m, 0xB1), m);
	return _mm_add_ps(_mm_shuffle_ps(s, s, 0x1B), s);
}

static inline __m128 Normalize(__m128 v, __m128 lenSq)
{
	const __m128 r = _mm_rsqrt_ps(lenSq);
	return _mm_mul_ps(_mm_mul_ps(_mm_sub_ps(_mm_set1_ps(3.0f), _mm_mul_ps(_mm_mul_ps(r, lenSq), r)),
		_mm_mul_ps(r, _mm_set1_ps(0.5f))), v);
}

static inline __m128 LoadQuat(const Quat_t& q) { return _mm_loadu_ps(&q.x); }
static inline void StoreQuat(Quat_t& q, __m128 v) { _mm_storeu_ps(&q.x, v); }

// Half-angle sincos with a 3-term Cody-Waite reduction, then the XYZ euler
// quaternion.
static __m128 AngleQuaternion(const Vec3_t& angles)
{
	const __m128 maskXYZ = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));
	const __m128 in = _mm_setr_ps(angles.x, angles.y, angles.z, 0.0f);
	const __m128 half = _mm_mul_ps(_mm_and_ps(in, maskXYZ), _mm_set1_ps(0.5f));

	const __m128i k = _mm_cvtps_epi32(_mm_mul_ps(_mm_set1_ps(AsFloat(0x3F22F983)), half));
	const __m128i one = _mm_set1_epi32(1);
	const __m128i two = _mm_set1_epi32(2);
	const __m128i sinQuad = _mm_and_si128(two, k);
	const __m128i cosQuad = _mm_and_si128(_mm_add_epi32(one, k), two);
	const __m128 kf = _mm_cvtepi32_ps(k);
	const __m128 even = _mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(one, k), _mm_setzero_si128()));

	const __m128 x = _mm_sub_ps(_mm_sub_ps(_mm_sub_ps(half,
		_mm_mul_ps(_mm_set1_ps(AsFloat(0x3FC91000)), kf)),
		_mm_mul_ps(_mm_set1_ps(AsFloat(0xB6957000)), kf)),
		_mm_mul_ps(_mm_set1_ps(AsFloat(0xB06F4B9E)), kf));
	const __m128 x2 = _mm_mul_ps(x, x);

	const __m128 sinPoly = _mm_add_ps(_mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_add_ps(
		_mm_mul_ps(_mm_set1_ps(AsFloat(0xB94D6102)), x2), _mm_set1_ps(AsFloat(0x3C0885D2))), x2),
		_mm_set1_ps(AsFloat(0xBE2AAAA8))), _mm_mul_ps(x2, x)), x);
	const __m128 cosPoly = _mm_add_ps(_mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_add_ps(
		_mm_mul_ps(_mm_set1_ps(AsFloat(0x37CF14C2)), x2), _mm_set1_ps(AsFloat(0xBAB60B22))), x2),
		_mm_set1_ps(AsFloat(0x3D2AAAA9))), x2), _mm_set1_ps(-0.5f)), x2), _mm_set1_ps(1.0f));

	const __m128 s = _mm_xor_ps(_mm_or_ps(_mm_andnot_ps(even, cosPoly), _mm_and_ps(sinPoly, even)),
		_mm_castsi128_ps(_mm_slli_epi32(sinQuad, 30)));
	const __m128 c = _mm_xor_ps(_mm_or_ps(_mm_andnot_ps(even, sinPoly), _mm_and_ps(cosPoly, even)),
		_mm_castsi128_ps(_mm_slli_epi32(cosQuad, 30)));

	alignas(16) float sinv[4], cosv[4];
	_mm_store_ps(sinv, s);
	_mm_store_ps(cosv, c);

	const float cxsy = cosv[0] * sinv[1];
	const float cysx = cosv[1] * sinv[0];
	const float cycx = cosv[1] * cosv[0];
	const float sysx = sinv[1] * sinv[0];
	return _mm_setr_ps(
		cosv[2] * cysx - sinv[2] * cxsy,
		cosv[2] * cxsy + sinv[2] * cysx,
		sinv[2] * cycx - cosv[2] * sysx,
		cosv[2] * cycx + sinv[2] * sysx);
}

static inline float HalfToFloat(uint16_t h)
{
	const uint32_t mag = h & 0x7FFFu;
	uint32_t bits;
	if (mag < 0x400u)
	{
		float f = AsFloat((mag << 13) + 0x38800000u) - AsFloat(0x38800000u);
		memcpy(&bits, &f, 4);
	}
	else
	{
		bits = (mag << 13) + 0x38000000u + (mag >= 0x7C00u ? 0x38000000u : 0u);
	}
	bits |= (h ^ mag) << 16;
	return AsFloat(bits);
}

static inline Vec3_t ReadHalf3(const uint8_t* p)
{
	return { HalfToFloat(RdU16(p)), HalfToFloat(RdU16(p + 2)), HalfToFloat(RdU16(p + 4)) };
}

//-----------------------------------------------------------------------------
// Curve-RLE tracks
//-----------------------------------------------------------------------------
struct AxisPtr_t
{
	const uint8_t* axis[3];
	bool present[3];
};

static bool Rle_ReadAxes(const Region_t& r, const uint8_t* vp, AxisPtr_t& out)
{
	if (!r.Has(vp, 4))
		return false;
	const uint16_t word = RdU16(vp);
	const uint8_t* x = vp + (word & 0x1FFF);
	out.axis[0] = x;
	out.axis[1] = x + 2 * vp[2];
	out.axis[2] = x + 2 * vp[3];
	out.present[0] = (word & 0x8000) != 0;
	out.present[1] = (word & 0x4000) != 0;
	out.present[2] = (word & 0x2000) != 0;
	return true;
}

static bool Rle_Rotation(const Region_t& r, int frame, float frac, uint16_t trackHdr,
	const uint8_t*& cur, const Vec3_t& baseRot, Quat_t& out)
{
	if (!(trackHdr & 0x4000))
	{
		if (!r.Has(cur, 8))
			return false;
		const uint64_t v = RdU64(cur);
		cur += 8;
		const float x = static_cast<float>(static_cast<int>(v & 0x1FFFFF) - 0x100000) * QUAT64_STEP;
		const float y = static_cast<float>(static_cast<int>((v >> 21) & 0x1FFFFF) - 0x100000) * QUAT64_STEP;
		const float z = static_cast<float>(static_cast<int>((v >> 42) & 0x1FFFFF) - 0x100000) * QUAT64_STEP;
		const float wSq = 1.0f - ((y * y + x * x) + z * z);
		float w = wSq < 0.0f ? wSq : sqrtf(wSq);
		if (static_cast<int64_t>(v) < 0)
			w = -w;
		out = { x, y, z, w };
		return true;
	}

	AxisPtr_t ax;
	if (!Rle_ReadAxes(r, cur, ax))
		return false;
	cur += 4;

	const float base[3] = { baseRot.x, baseRot.y, baseRot.z };
	if (frac == 0.0f)
	{
		float e[3];
		for (int i = 0; i < 3; ++i)
		{
			e[i] = base[i];
			if (ax.present[i] && !Curve_Value(r, ax.axis[i], frame, ROT_SCALE, e[i]))
				return false;
		}
		StoreQuat(out, AngleQuaternion({ e[0], e[1], e[2] }));
		return true;
	}

	float a[3], b[3];
	for (int i = 0; i < 3; ++i)
	{
		a[i] = b[i] = base[i];
		if (ax.present[i] && !Curve_Pair(r, ax.axis[i], frame, ROT_SCALE, a[i], b[i]))
			return false;
	}

	if (a[0] == b[0] && a[1] == b[1] && a[2] == b[2])
	{
		StoreQuat(out, AngleQuaternion({ a[0], a[1], a[2] }));
		return true;
	}

	const __m128 q0 = AngleQuaternion({ a[0], a[1], a[2] });
	const __m128 q1 = AngleQuaternion({ b[0], b[1], b[2] });
	const __m128 t = _mm_set1_ps(frac);
	const __m128 sign = _mm_and_ps(Dot4(q0, q1), _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0x80000000))));
	const __m128 blend = _mm_add_ps(_mm_mul_ps(_mm_xor_ps(sign, q1), t),
		_mm_mul_ps(_mm_sub_ps(_mm_set1_ps(1.0f), t), q0));
	const __m128 lenSq = Dot4(blend, blend);
	const __m128 zero = _mm_cmpeq_ps(lenSq, _mm_setzero_ps());
	StoreQuat(out, _mm_or_ps(_mm_andnot_ps(zero, Normalize(blend, lenSq)), _mm_and_ps(zero, blend)));
	return true;
}

// Animated position and scale add the track value to what the pose holds.
static bool Rle_AddAxes(const Region_t& r, const AxisPtr_t& ax, int frame, float frac, float scale, float* out)
{
	const float inv = 1.0f - frac;
	for (int i = 0; i < 3; ++i)
	{
		if (!ax.present[i])
			continue;
		if (frac == 0.0f)
		{
			float v;
			if (!Curve_Value(r, ax.axis[i], frame, scale, v))
				return false;
			out[i] = v + out[i];
		}
		else
		{
			float a, b;
			if (!Curve_Pair(r, ax.axis[i], frame, scale, a, b))
				return false;
			out[i] = (inv * a + b * frac) + out[i];
		}
	}
	return true;
}

static bool Rle_Position(const Region_t& r, int frame, float frac, uint16_t trackHdr,
	const uint8_t*& cur, Vec3_t& out)
{
	if (!(trackHdr & 0x8000))
	{
		if (!r.Has(cur, 6))
			return false;
		out = ReadHalf3(cur);
		cur += 6;
		return true;
	}

	if (!r.Has(cur, 8))
		return false;
	float scale;
	memcpy(&scale, cur, 4);
	AxisPtr_t ax;
	if (!Rle_ReadAxes(r, cur + 4, ax))
		return false;
	cur += 8;
	return Rle_AddAxes(r, ax, frame, frac, scale, &out.x);
}

static bool Rle_Scale(const Region_t& r, int frame, float frac, uint16_t trackHdr,
	const uint8_t*& cur, Vec3_t& out)
{
	if (!(trackHdr & 0x2000))
	{
		if (!r.Has(cur, 6))
			return false;
		out = ReadHalf3(cur);
		cur += 6;
		return true;
	}

	AxisPtr_t ax;
	if (!Rle_ReadAxes(r, cur, ax))
		return false;
	cur += 4;
	return Rle_AddAxes(r, ax, frame, frac, SCALE_SCALE, &out.x);
}

//-----------------------------------------------------------------------------
// Section and frame selection
//-----------------------------------------------------------------------------
struct Section_t
{
	Region_t region;
	const uint8_t* data;
	int localFrame;
	int length;
};

static bool SelectSection(const Anim_t& anim, int frame, Section_t& sec)
{
	sec.localFrame = frame;
	int32_t entry = 0;
	if (!anim.sectionFrames)
	{
		sec.length = anim.numFrames;
	}
	else if (frame < anim.stallFrames)
	{
		sec.length = anim.stallFrames;
	}
	else
	{
		const int s = (frame - anim.stallFrames) / anim.sectionFrames;
		const int start = anim.stallFrames + anim.sectionFrames * s;
		sec.localFrame = frame - start;
		sec.length = anim.numFrames - start <= anim.sectionFrames ? anim.numFrames - start : anim.sectionFrames;
		if (s >= 0)
		{
			if (static_cast<uint32_t>(s) >= anim.numSections)
				return false;
			entry = anim.sectionTable[s];
		}
	}

	if (entry < 0)
	{
		const uint32_t off = static_cast<uint32_t>(~entry);
		if (!anim.extn || off >= anim.extnSize)
			return false;
		sec.region = { anim.extn, anim.extn + anim.extnSize, false };
		sec.data = anim.extn + off;
		return true;
	}

	if (!anim.data || static_cast<uint32_t>(entry) >= anim.dataSize)
		return false;
	sec.region = { anim.data, anim.data + anim.dataSize, false };
	sec.data = anim.data + entry;
	return true;
}

struct FrameInfo_t
{
	float frac;
	bool inNoInterp;
	const float* rangeWeights;
};

static FrameInfo_t SelectFrame(const Anim_t& anim, float frame)
{
	const uint32_t whole = static_cast<uint32_t>(static_cast<int>(frame));
	FrameInfo_t fi = { frame - static_cast<float>(static_cast<int>(frame)), false, nullptr };
	for (uint32_t i = 0; i < anim.numNoInterp; ++i)
	{
		const NoInterpRange_t& range = anim.noInterp[i];
		if (whole >= range.firstFrame && (!range.lastFrame || whole <= range.lastFrame))
		{
			fi.inNoInterp = true;
			fi.rangeWeights = range.boneWeights;
			break;
		}
	}
	return fi;
}

static float BoneFrac(const Rig_t& rig, const FrameInfo_t& fi, int bone)
{
	if (rig.flags && (rig.flags[bone] & BONE_NO_INTERP))
		return 0.0f;
	if (fi.inNoInterp && (!fi.rangeWeights || fi.rangeWeights[bone] > 0.0f))
		return 0.0f;
	return fi.frac;
}

static inline uint8_t BoneFlags6(const uint8_t* bfa, int bone)
{
	const int bit = bone * 6;
	return static_cast<uint8_t>(((bfa[bit >> 3] | (bfa[(bit >> 3) + 1] << 8)) >> (bit & 7)) & 0x3F);
}

static inline bool InMask(const BoneSet_t& bones, int modelBone)
{
	return modelBone >= 0 && (bones.mask[modelBone >> 5] >> (modelBone & 31)) & 1u;
}

//-----------------------------------------------------------------------------
// Purpose: pose one anim at one cycle into the model bones of the set
//-----------------------------------------------------------------------------
bool CalcAnimation(const Rig_t& rig, const Anim_t& anim, float cycle, const BoneSet_t& bones, const Pose_t& pose)
{
	if (rig.numBones <= 0 || rig.numBones > MAX_RIG_BONES)
		return false;

	// No S30 sequence ships datapoint anims; that codec is left to the stock path.
	if (anim.flags & ANIM_DATAPOINT)
		return false;

	const bool bDelta = (anim.flags & ANIM_DELTA) != 0;

	Vec3_t baseRot[MAX_RIG_BONES];
	for (int i = 0; i < bones.count; ++i)
	{
		const int m = bones.list[i];
		const int a = bones.modelToAnim[m];
		pose.scale[m] = { 1.0f, 1.0f, 1.0f };
		if (bDelta || a < 0)
		{
			pose.q[m] = { 0.0f, 0.0f, 0.0f, 1.0f };
			pose.pos[m] = { 0.0f, 0.0f, 0.0f };
		}
		else
		{
			pose.q[m] = rig.quat[a];
			pose.pos[m] = rig.pos[a];
		}
	}
	for (int a = 0; a < rig.numBones; ++a)
		baseRot[a] = bDelta ? Vec3_t{ 0.0f, 0.0f, 0.0f } : rig.rot[a];

	if (!(anim.flags & ANIM_VALID))
		return true;

	const float frame = static_cast<float>(anim.numFrames - 1) * cycle;
	const FrameInfo_t fi = SelectFrame(anim, frame);

	Section_t sec;
	if (!SelectSection(anim, static_cast<int>(frame), sec))
		return false;

	const Region_t& r = sec.region;
	const uint8_t* bfa = sec.data;
	if (anim.flags & ANIM_CURVES)
		bfa += 4;

	const int bfaSize = ((6 * rig.numBones + 7) / 8 + 1) & ~1;
	if (!r.Has(bfa, bfaSize + 1))
		return false;
	const uint8_t* track = bfa + bfaSize;

	for (int bone = 0; bone < rig.numBones; ++bone)
	{
		const uint8_t flags = BoneFlags6(bfa, bone);
		const int model = bones.animToModel[bone];
		const bool bHasTrack = (flags & 7) != 0;

		uint16_t trackSize = 0;
		if (bHasTrack)
		{
			if (!r.Has(track, 2))
				return false;
			trackSize = RdU16(track) & 0x1FFF;
		}

		if (!InMask(bones, model))
		{
			track += trackSize;
			continue;
		}

		const float frac = BoneFrac(rig, fi, bone);
		if (bHasTrack)
		{
			const Region_t tr = { track, track + trackSize, false };
			if (!r.Has(track, trackSize))
				return false;

			const uint8_t* cur = track + 2;
			const uint16_t hdr = RdU16(track);
			bool bOk = true;
			if (flags & 1)
				bOk = Rle_Position(tr, sec.localFrame, frac, hdr, cur, pose.pos[model]);
			if (bOk && (flags & 2))
				bOk = Rle_Rotation(tr, sec.localFrame, frac, hdr, cur, baseRot[bone], pose.q[model]);
			if (bOk && (flags & 4))
				bOk = Rle_Scale(tr, sec.localFrame, frac, hdr, cur, pose.scale[model]);

			if (!bOk || tr.bad)
				return false;
			track += trackSize;
		}

	}

	return !r.bad;
}
} // namespace AnimS30

#pragma float_control(pop)
