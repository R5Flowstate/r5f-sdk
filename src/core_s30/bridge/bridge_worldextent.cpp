//=============================================================================//
//
// Purpose: run the S30 client at the dedi's raised world range (+/-262144).
//
// The dedi scales every world-range constant by 4, moves cell origins from
// 0x10000 to 0x40000 and writes bitcoords with 18 integer bits. This applies the
// same scale to the S30 client's own sites: each site carries its exact
// instruction bytes and nothing is written unless all of them verify. Constant
// pool loads are redirected to private scaled copies; the shared pool entries
// stay untouched (quantizers read them too).
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "thirdparty/detours/include/detours.h"
#include "bridge_worldextent.h"
#include "s30_image.h"
#include "s30_log.h"
#include "s30_pattern.h"

static const int WORLD_EXTENT_SHIFT = 2;
static const int COORD_INTEGER_BITS = 16;
static const int COORD_FRACTIONAL_BITS = 5;
static const float COORD_RESOLUTION = 1.0f / (1 << COORD_FRACTIONAL_BITS);

enum WorldExtentKind_e : uint8_t
{
	WE_RIP,      // rip-relative load of a stock range constant
	WE_IMM_F32,  // float immediate
	WE_IMM_CELL, // integer cell origin offset (0x10000)
};

struct WorldExtentFunc_s
{
	const char* m_pszName;
	const char* m_pszPattern;
};

struct WorldExtentSite_s
{
	uint8_t m_nFunc;
	uint16_t m_nOffset;
	uint8_t m_nLen;
	uint8_t m_nField;
	WorldExtentKind_e m_eKind;
	uint8_t m_Bytes[15];
};

#define WE_FUNC(name, pat) { name, pat }

static const WorldExtentFunc_s s_worldExtentFuncs[] =
{
	WE_FUNC("MapLoad_ExtentGate", "48 89 5C 24 20 55 56 57 41 55 41 56 48 81 EC 70 02 00 00"),
	WE_FUNC("Ent_SetOriginWarn", "48 83 EC 48 F3 0F 10 15"),
	WE_FUNC("Vec_ClampWorld1", "40 53 48 81 EC 80 00 00 00 F3 0F 10 05"),
	WE_FUNC("Vec_ClampWorld2", "48 89 5C 24 08 57 48 83 EC 30 48 8B DA 48 8B F9 E8 ?? ?? ?? ?? 83 F8 07"),
	WE_FUNC("Vec_ClampWorld3", "48 8B C4 55 53 56 57 41 54 41 57 48 8D A8 48 FD FF FF"),
	WE_FUNC("Vec_ClampWorld4", "40 53 48 83 EC 50 80 B9 A2 09 00 00 00"),
	WE_FUNC("Vec_ClampWorld5", "48 8B C4 48 89 78 20 55 48 8D 68 B8"),
	WE_FUNC("Ent_OriginInBounds", "48 89 5C 24 08 57 48 83 EC 20 48 8B 01 48 8B FA 48 8B D9 FF 50 40"),
	WE_FUNC("Ray_ValidateWorld", "48 8B C4 48 89 58 08 F3 0F 11 58 20 F3 0F 11 50 18 F3 0F 11 48 10 55 56"),
	WE_FUNC("Coll_ClampBoundsA", "44 89 4C 24 20 53 57 48 81 EC 08 03 00 00"),
	WE_FUNC("Coll_ClampBoundsK0@6B6", "66 0F 6F 2D ?? ?? ?? ?? 49 8B C2 48 0F AF 87 D0 00 00 00"),
	WE_FUNC("Coll_ClampBoundsK1@6BA", "66 0F 6F 35 ?? ?? ?? ?? 66 0F 6F 15 ?? ?? ?? ?? 48 8B 87 D8 00 00 00"),
	WE_FUNC("Coll_ClampBoundsK2@6BA", "66 0F 6F 35 ?? ?? ?? ?? 66 0F 6F 15 ?? ?? ?? ?? 0F C6 DB E1"),
	WE_FUNC("Coll_ClampBoundsK3", "4C 89 44 24 18 55 53 56 57 41 54 48 8D AC 24 50 FF FF FF"),
	WE_FUNC("Coll_ClampBoundsK4", "40 53 55 56 57 41 56 41 57 48 81 EC B8 01 00 00 48 8B 69 08"),
	WE_FUNC("Coll_ClampBoundsK5", "F3 0F 11 5C 24 20 53 55 56 57 41 54 41 56 48 81 EC B8 01 00 00 48 8B 71 08"),
	WE_FUNC("Coll_ClampBoundsK6", "F3 0F 11 5C 24 20 53 55 56 57 41 54 41 56 48 81 EC B8 01 00 00 4C 8B 71 08"),
	WE_FUNC("Coll_ClampBoundsK7", "F3 0F 11 5C 24 20 53 55 56 57 41 54 41 56 48 81 EC B8 01 00 00 4C 8B 61 08"),
	WE_FUNC("Cell_ToEntOrigin1", "48 89 5C 24 08 57 48 83 EC 20 8B 81 D0 00 00 00"),
	WE_FUNC("Cell_ToEntOrigin2", "40 53 48 83 EC 20 48 8B 41 E8 48 8B D9 48 83 C1 E8"),
	WE_FUNC("Cell_FromCoord", "0F 57 C0 44 8B C1 0F 2F C1 76 ?? F3 0F 58 0D"),
	WE_FUNC("Cell_ToCoord", "8B C1 0F 28 DA 0F AF C2 0F 57 C0 2D 00 00 01 00"),
	WE_FUNC("Cell_RecordOrigin", "40 57 48 83 EC 60 44 0F B6 81 82 18 00 00"),
	WE_FUNC("Mover_MoveToRangeCl1", "48 89 5C 24 08 57 48 83 EC 60 80 B9 74 18 00 00 00 48 8B FA"),
	WE_FUNC("Mover_MoveToRangeCl2", "48 89 5C 24 08 57 48 83 EC 60 80 B9 74 18 00 00 00 48 8B DA"),
	WE_FUNC("Tracer_ClipToWorld", "48 8B C4 55 48 8D 68 C8 48 81 EC 30 01 00 00 F3 0F 10 69 04"),
	WE_FUNC("Move_NoClipBound", "48 8B C4 48 81 EC F8 00 00 00 0F 29 70 E8"),
	WE_FUNC("Phys_OriginBound", "40 53 48 83 EC 70 48 8B 01 48 8B D9"),
	WE_FUNC("Batch_PosBound", "48 8B C4 48 89 58 08 48 89 70 10 48 89 78 18 55 41 54 41 55 41 56 41 57 48 81 EC 50 07 00 00"),
};

static const WorldExtentSite_s s_worldExtentSites[] =
{
	{  0, 0x0A26,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x3D, 0xFE, 0x28, 0x62, 0x01 } },
	{  0, 0x0A2E,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x35, 0x2A, 0x26, 0x62, 0x01 } },
	{  1, 0x0004,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x15, 0xC4, 0xE7, 0x1A, 0x01 } },
	{  1, 0x0013,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0x81, 0xEA, 0x1A, 0x01 } },
	{  2, 0x0009,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0x8B, 0x62, 0x1B, 0x01 } },
	{  2, 0x0019,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x35, 0xAB, 0x5F, 0x1B, 0x01 } },
	{  3, 0x0033,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x2D, 0xB5, 0x3E, 0x16, 0x01 } },
	{  3, 0x0045,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0x6F, 0x41, 0x16, 0x01 } },
	{  3, 0x0053,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0x91, 0x3E, 0x16, 0x01 } },
	{  4, 0x0949,  9,  5, WE_RIP, { 0xF3, 0x44, 0x0F, 0x10, 0x25, 0xCA, 0x33, 0x0C, 0x01 } },
	{  4, 0x095F,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0xB9, 0x33, 0x0C, 0x01 } },
	{  4, 0x0986,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0x5E, 0x36, 0x0C, 0x01 } },
	{  5, 0x00C6,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0x7E, 0xDA, 0xF1, 0x00 } },
	{  5, 0x00D1,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0x43, 0xDD, 0xF1, 0x00 } },
	{  5, 0x00DB,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x30, 0xFD, 0xFF, 0x7F, 0x47 } },
	{  5, 0x00EA,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x30, 0x00, 0x00, 0x80, 0xC7 } },
	{  5, 0x00FD,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x34, 0xFD, 0xFF, 0x7F, 0x47 } },
	{  5, 0x010C,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x34, 0x00, 0x00, 0x80, 0xC7 } },
	{  5, 0x011F,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x38, 0xFD, 0xFF, 0x7F, 0x47 } },
	{  5, 0x012E,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x38, 0x00, 0x00, 0x80, 0xC7 } },
	{  6, 0x00A8,  9,  5, WE_RIP, { 0xF3, 0x44, 0x0F, 0x10, 0x15, 0xBF, 0x64, 0xEA, 0x00 } },
	{  6, 0x00CA,  9,  5, WE_RIP, { 0xF3, 0x44, 0x0F, 0x10, 0x25, 0x69, 0x67, 0xEA, 0x00 } },
	{  6, 0x01B4,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x1C, 0x30, 0x00, 0x00, 0x80, 0x47 } },
	{  6, 0x01C8,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x1C, 0x30, 0x00, 0x00, 0x80, 0xC7 } },
	{  7, 0x002A,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0x8A, 0x6F, 0xEE, 0x00 } },
	{  7, 0x003B,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0xAD, 0x6C, 0xEE, 0x00 } },
	{  8, 0x00E1,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0x83, 0xDB, 0xD3, 0x00 } },
	{  8, 0x00F3,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0xA5, 0xD8, 0xD3, 0x00 } },
	{  9, 0x086B,  7,  3, WE_RIP, { 0x0F, 0x28, 0x15, 0x0E, 0xD4, 0xD0, 0x00 } },
	{  9, 0x0899,  7,  3, WE_RIP, { 0x0F, 0x28, 0x1D, 0xE0, 0xD7, 0xD0, 0x00 } },
	{ 10, 0x0000,  8,  4, WE_RIP, { 0x66, 0x0F, 0x6F, 0x2D, 0x32, 0xB7, 0xCB, 0x00 } },
	{ 11, 0x0000,  8,  4, WE_RIP, { 0x66, 0x0F, 0x6F, 0x35, 0x5E, 0xA8, 0xCB, 0x00 } },
	{ 12, 0x0000,  8,  4, WE_RIP, { 0x66, 0x0F, 0x6F, 0x35, 0xAE, 0x99, 0xCB, 0x00 } },
	{ 13, 0x06AE,  8,  4, WE_RIP, { 0x66, 0x0F, 0x6F, 0x35, 0x0A, 0x8B, 0xCB, 0x00 } },
	{ 14, 0x0616,  9,  5, WE_RIP, { 0x66, 0x44, 0x0F, 0x6F, 0x35, 0xA1, 0x7A, 0xCB, 0x00 } },
	{ 14, 0x07AD,  8,  4, WE_RIP, { 0x66, 0x0F, 0x6F, 0x35, 0x0B, 0x79, 0xCB, 0x00 } },
	{ 15, 0x05C5,  9,  5, WE_RIP, { 0x66, 0x44, 0x0F, 0x6F, 0x2D, 0x92, 0x6B, 0xCB, 0x00 } },
	{ 15, 0x0766,  8,  4, WE_RIP, { 0x66, 0x0F, 0x6F, 0x35, 0xF2, 0x69, 0xCB, 0x00 } },
	{ 16, 0x05CC,  9,  5, WE_RIP, { 0x66, 0x44, 0x0F, 0x6F, 0x2D, 0xFB, 0x5D, 0xCB, 0x00 } },
	{ 16, 0x0771,  8,  4, WE_RIP, { 0x66, 0x0F, 0x6F, 0x35, 0x57, 0x5C, 0xCB, 0x00 } },
	{ 17, 0x0562,  9,  5, WE_RIP, { 0x66, 0x44, 0x0F, 0x6F, 0x2D, 0x95, 0x50, 0xCB, 0x00 } },
	{ 17, 0x070C,  8,  4, WE_RIP, { 0x66, 0x0F, 0x6F, 0x35, 0xEC, 0x4E, 0xCB, 0x00 } },
	{ 18, 0x0064,  5,  1, WE_IMM_CELL, { 0xB8, 0x00, 0x00, 0x01, 0x00 } },
	{ 18, 0x0184,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 18, 0x0196,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 18, 0x01B2,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 18, 0x01DE,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 18, 0x01F4,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 18, 0x01F9,  6,  2, WE_IMM_CELL, { 0x81, 0xEA, 0x00, 0x00, 0x01, 0x00 } },
	{ 19, 0x0033,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 19, 0x0046,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 19, 0x0063,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 19, 0x0090,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 19, 0x00A8,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 19, 0x00AD,  7,  3, WE_IMM_CELL, { 0x41, 0x81, 0xE8, 0x00, 0x00, 0x01, 0x00 } },
	{ 20, 0x000B,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x58, 0x0D, 0xAD, 0x2C, 0xE4, 0x00 } },
	{ 20, 0x0026,  5,  1, WE_IMM_CELL, { 0xB8, 0x00, 0x00, 0x01, 0x00 } },
	{ 21, 0x000B,  5,  1, WE_IMM_CELL, { 0x2D, 0x00, 0x00, 0x01, 0x00 } },
	{ 22, 0x0143,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x15, 0x15, 0x87, 0xE3, 0x00 } },
	{ 22, 0x0182,  5,  1, WE_IMM_CELL, { 0xB8, 0x00, 0x00, 0x01, 0x00 } },
	{ 22, 0x01B9,  5,  1, WE_IMM_CELL, { 0xB8, 0x00, 0x00, 0x01, 0x00 } },
	{ 22, 0x01EE,  5,  1, WE_IMM_CELL, { 0xB8, 0x00, 0x00, 0x01, 0x00 } },
	{ 23, 0x00CF,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0x01, 0xFA, 0xE3, 0x00 } },
	{ 23, 0x00E0,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0x44, 0xF7, 0xE3, 0x00 } },
	{ 24, 0x00CF,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0xD1, 0xF7, 0xE3, 0x00 } },
	{ 24, 0x00E0,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0x14, 0xF5, 0xE3, 0x00 } },
	{ 25, 0x00DC,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0xB8, 0xE2, 0xE1, 0x00 } },
	{ 25, 0x0101,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0x5F, 0xE5, 0xE1, 0x00 } },
	{ 25, 0x0157,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x40, 0xFD, 0xFF, 0x7F, 0xC7 } },
	{ 25, 0x0164,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x44, 0xFD, 0xFF, 0x7F, 0xC7 } },
	{ 25, 0x0171,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x48, 0xFD, 0xFF, 0x7F, 0xC7 } },
	{ 25, 0x0179,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x50, 0xFD, 0xFF, 0x7F, 0x47 } },
	{ 25, 0x0181,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x54, 0xFD, 0xFF, 0x7F, 0x47 } },
	{ 25, 0x0189,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x24, 0x58, 0xFD, 0xFF, 0x7F, 0x47 } },
	{ 26, 0x037C,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0x90, 0x6A, 0xEA, 0x00 } },
	{ 26, 0x0387,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x25, 0xB9, 0x67, 0xEA, 0x00 } },
	{ 27, 0x0056,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x3D, 0xEA, 0xC3, 0xE6, 0x00 } },
	{ 27, 0x005E,  9,  5, WE_RIP, { 0xF3, 0x44, 0x0F, 0x10, 0x05, 0xAD, 0xC6, 0xE6, 0x00 } },
	{ 27, 0x00EB,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x0C, 0x30, 0x00, 0xFF, 0x7F, 0x47 } },
	{ 27, 0x00FB,  8,  4, WE_IMM_F32, { 0xC7, 0x44, 0x0C, 0x30, 0x00, 0xFF, 0x7F, 0xC7 } },
	{ 28, 0x0421,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x05, 0x1B, 0x58, 0x11, 0x01 } },
	{ 28, 0x042E,  8,  4, WE_RIP, { 0xF3, 0x0F, 0x10, 0x0D, 0x42, 0x55, 0x11, 0x01 } },
};

static const int kNumFuncs = sizeof(s_worldExtentFuncs) / sizeof(s_worldExtentFuncs[0]);
static const int kNumSites = sizeof(s_worldExtentSites) / sizeof(s_worldExtentSites[0]);
static const int kMaxCells = 32;
static const int kCellBytes = 16;

// Bitcoord reader. Its integer width is inlined, so the reader is replaced whole.
static const char* const s_pszPatternReadBitCoord =
	"48 89 5C 24 18 48 89 6C 24 20 56 57 41 56 41 57 8B 51 20 4C 8D 71 20 8B 41 24 8B FA";
// lea edx, [int - 1]; mov r8d, 16; mov rcx, buf -- r8d is the written integer width.
static const char* const s_pszPatternWriteCoordWidth = "41 8D 53 FF 41 B8 10 00 00 00 48 8B CF";

static bool s_bRaised = false;
static float (*v_ReadBitCoord)(uint8_t* pBuf) = nullptr;

bool S30WorldExtent_IsRaised(void)
{
	return s_bRaised;
}

int S30WorldExtent_CoordIntegerBits(void)
{
	return s_bRaised ? COORD_INTEGER_BITS + WORLD_EXTENT_SHIFT : COORD_INTEGER_BITS;
}

//-----------------------------------------------------------------------------
// Bit reader on the engine's read buffer, same refill and overflow rules:
// +0x08 overflow flag, +0x20 cached word, +0x24 bits left in it,
// +0x28 next word, +0x30 last word.
//-----------------------------------------------------------------------------
static const int BUF_OVERFLOW = 0x08;
static const int BUF_CACHE = 0x20;
static const int BUF_LEFT = 0x24;
static const int BUF_NEXT = 0x28;
static const int BUF_LAST = 0x30;

static uint32_t WorldExtent_FetchWord(uint8_t* const pBuf, bool& bOverflow)
{
	const uint32_t* const pNext = *reinterpret_cast<const uint32_t**>(pBuf + BUF_NEXT);
	const uint32_t* const pLast = *reinterpret_cast<const uint32_t**>(pBuf + BUF_LAST);
	bOverflow = false;
	if (pNext == pLast)
	{
		*reinterpret_cast<const uint32_t**>(pBuf + BUF_NEXT) = pNext + 1;
		bOverflow = true;
		return 0;
	}
	if (pNext > pLast)
	{
		pBuf[BUF_OVERFLOW] = 1;
		return 0;
	}
	*reinterpret_cast<const uint32_t**>(pBuf + BUF_NEXT) = pNext + 1;
	return *pNext;
}

static uint32_t WorldExtent_ReadBits(uint8_t* const pBuf, const int nBits)
{
	uint32_t& nCache = *reinterpret_cast<uint32_t*>(pBuf + BUF_CACHE);
	int& nLeft = *reinterpret_cast<int*>(pBuf + BUF_LEFT);
	bool bEnd = false;

	if (nLeft >= nBits)
	{
		const uint32_t nValue = nCache & ((1u << nBits) - 1);
		nLeft -= nBits;
		if (nLeft)
		{
			nCache >>= nBits;
			return nValue;
		}
		nLeft = 32;
		nCache = WorldExtent_FetchWord(pBuf, bEnd);
		if (bEnd)
			nLeft = 1;
		return nValue;
	}

	const int nNeed = nBits - nLeft;
	const uint32_t nOld = nCache;
	const uint32_t nWord = WorldExtent_FetchWord(pBuf, bEnd);
	if (bEnd)
	{
		nLeft = 1;
		pBuf[BUF_OVERFLOW] = 1;
	}
	nCache = nWord;
	if (pBuf[BUF_OVERFLOW])
		return 0;
	const uint32_t nValue = nOld | ((nWord & ((1u << nNeed) - 1)) << nLeft);
	nLeft = 32 - nNeed;
	nCache = nWord >> nNeed;
	return nValue;
}

static float h_ReadBitCoord(uint8_t* const pBuf)
{
	const uint32_t bInt = WorldExtent_ReadBits(pBuf, 1);
	const uint32_t bFract = WorldExtent_ReadBits(pBuf, 1);
	if (!bInt && !bFract)
		return 0.0f;

	const uint32_t bSign = WorldExtent_ReadBits(pBuf, 1);
	const int nInt = bInt ? static_cast<int>(WorldExtent_ReadBits(pBuf, COORD_INTEGER_BITS + WORLD_EXTENT_SHIFT)) + 1 : 0;
	const int nFract = bFract ? static_cast<int>(WorldExtent_ReadBits(pBuf, COORD_FRACTIONAL_BITS)) : 0;
	const float flValue = static_cast<float>(nFract) * COORD_RESOLUTION + static_cast<float>(nInt);
	return bSign ? -flValue : flValue;
}

//-----------------------------------------------------------------------------
// Site rewrite
//-----------------------------------------------------------------------------
static bool WorldExtent_IsStockBits(const uint32_t nBits)
{
	switch (nBits)
	{
	case 0x47800000: // 65536
	case 0xC7800000:
	case 0x477FFFFD: // largest clamp value below 65536
	case 0xC77FFFFD:
	case 0x477FFF00: // 65535, origin bound
	case 0xC77FFF00:
	case 0x48000000: // 131072, coordinate extent
	case 0xC8000000:
		return true;
	default:
		return false;
	}
}

// Multiplies a normal float by 1<<WORLD_EXTENT_SHIFT through its exponent.
static uint32_t WorldExtent_ScaleBits(const uint32_t nBits)
{
	return nBits + (static_cast<uint32_t>(WORLD_EXTENT_SHIFT) << 23);
}

// Returns the replacement for a constant pool entry, creating it on first use.
static uint8_t* WorldExtent_CellFor(uint8_t* const pBlock, const uint8_t** const ppSrc, int& nCells, const uint8_t* const pSrc)
{
	for (int i = 0; i < nCells; ++i)
	{
		if (ppSrc[i] == pSrc)
			return pBlock + i * kCellBytes;
	}
	if (nCells >= kMaxCells)
		return nullptr;

	uint8_t* const pCell = pBlock + nCells * kCellBytes;
	memcpy(pCell, pSrc, kCellBytes);
	for (int lane = 0; lane < kCellBytes / 4; ++lane)
	{
		uint32_t nBits = 0;
		memcpy(&nBits, pCell + lane * 4, sizeof(nBits));
		if (WorldExtent_IsStockBits(nBits))
		{
			nBits = WorldExtent_ScaleBits(nBits);
			memcpy(pCell + lane * 4, &nBits, sizeof(nBits));
		}
	}
	ppSrc[nCells++] = pSrc;
	return pCell;
}

static bool WorldExtent_Write(uint8_t* const pDst, const void* const pSrc, const size_t nLen)
{
	DWORD nOld = 0;
	if (!VirtualProtect(pDst, nLen, PAGE_EXECUTE_READWRITE, &nOld))
		return false;
	memcpy(pDst, pSrc, nLen);
	VirtualProtect(pDst, nLen, nOld, &nOld);
	FlushInstructionCache(GetCurrentProcess(), pDst, nLen);
	return true;
}

bool S30WorldExtent_Install(void)
{
	if (strstr(GetCommandLineA(), "-world_extent_stock"))
	{
		S30Log("[WORLD-EXTENT] -world_extent_stock: world range stays +/-65536\n");
		return false;
	}

	uint8_t* pFuncs[kNumFuncs] = {};
	for (int i = 0; i < kNumFuncs; ++i)
	{
		int nMatches = 0;
		pFuncs[i] = S30Pattern_FindUnique(s_worldExtentFuncs[i].m_pszPattern, &nMatches);
		if (!pFuncs[i])
		{
			S30Log("[WORLD-EXTENT] %s unresolved (%d matches) -- world range stays +/-65536\n", s_worldExtentFuncs[i].m_pszName, nMatches);
			return false;
		}
	}
	for (int i = 0; i < kNumSites; ++i)
	{
		const WorldExtentSite_s& site = s_worldExtentSites[i];
		if (memcmp(pFuncs[site.m_nFunc] + site.m_nOffset, site.m_Bytes, site.m_nLen) != 0)
		{
			S30Log("[WORLD-EXTENT] %s+0x%X bytes differ -- world range stays +/-65536\n", s_worldExtentFuncs[site.m_nFunc].m_pszName, site.m_nOffset);
			return false;
		}
	}
	int nMatches = 0;
	uint8_t* const pRead = S30Pattern_FindUnique(s_pszPatternReadBitCoord, &nMatches);
	uint8_t* const pWidth = S30Pattern_FindUnique(s_pszPatternWriteCoordWidth);
	if (!pRead || !pWidth || pWidth[6] != COORD_INTEGER_BITS)
	{
		S30Log("[WORLD-EXTENT] bitcoord codec unresolved (read %d matches) -- world range stays +/-65536\n", nMatches);
		return false;
	}

	uint8_t* const pBlock = S30Image_AllocNear(0x1000, PAGE_READWRITE);
	if (!pBlock)
	{
		S30Log("[WORLD-EXTENT] no constant page near the image -- world range stays +/-65536\n");
		return false;
	}

	// Resolve every new field value first, then write.
	const uint8_t* srcCells[kMaxCells] = {};
	int nCells = 0;
	uint32_t newFields[kNumSites] = {};
	for (int i = 0; i < kNumSites; ++i)
	{
		const WorldExtentSite_s& site = s_worldExtentSites[i];
		uint8_t* const pInsn = pFuncs[site.m_nFunc] + site.m_nOffset;
		uint32_t nField = 0;
		memcpy(&nField, pInsn + site.m_nField, sizeof(nField));
		switch (site.m_eKind)
		{
		case WE_RIP:
		{
			const uint8_t* const pNext = pInsn + site.m_nLen;
			const uint8_t* const pCell = WorldExtent_CellFor(pBlock, srcCells, nCells, pNext + static_cast<int32_t>(nField));
			const int64_t nDisp = pCell ? (pCell - pNext) : INT64_MAX;
			if (nDisp > INT32_MAX || nDisp < INT32_MIN)
			{
				VirtualFree(pBlock, 0, MEM_RELEASE);
				S30Log("[WORLD-EXTENT] %s+0x%X constant out of reach -- world range stays +/-65536\n", s_worldExtentFuncs[site.m_nFunc].m_pszName, site.m_nOffset);
				return false;
			}
			newFields[i] = static_cast<uint32_t>(static_cast<int32_t>(nDisp));
			break;
		}
		case WE_IMM_F32:
			newFields[i] = WorldExtent_ScaleBits(nField);
			break;
		case WE_IMM_CELL:
			newFields[i] = static_cast<uint32_t>(static_cast<int32_t>(nField) * (1 << WORLD_EXTENT_SHIFT));
			break;
		}
	}
	DWORD nOld = 0;
	VirtualProtect(pBlock, 0x1000, PAGE_READONLY, &nOld);

	v_ReadBitCoord = reinterpret_cast<float (*)(uint8_t*)>(pRead);
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_ReadBitCoord), h_ReadBitCoord);
	const LONG nError = DetourTransactionCommit();
	if (nError != NO_ERROR)
	{
		S30Log("[WORLD-EXTENT] bitcoord reader hook failed (%ld) -- world range stays +/-65536\n", nError);
		return false;
	}

	for (int i = 0; i < kNumSites; ++i)
	{
		const WorldExtentSite_s& site = s_worldExtentSites[i];
		if (!WorldExtent_Write(pFuncs[site.m_nFunc] + site.m_nOffset + site.m_nField, &newFields[i], sizeof(uint32_t)))
		{
			S30Log("[WORLD-EXTENT] write failed at %s+0x%X after %d of %d sites -- exiting\n", s_worldExtentFuncs[site.m_nFunc].m_pszName, site.m_nOffset, i, kNumSites);
			S30Log_Flush();
			TerminateProcess(GetCurrentProcess(), 1);
		}
	}
	const uint8_t nWidth = COORD_INTEGER_BITS + WORLD_EXTENT_SHIFT;
	if (!WorldExtent_Write(pWidth + 6, &nWidth, sizeof(nWidth)))
	{
		S30Log("[WORLD-EXTENT] bitcoord width write failed -- exiting\n");
		S30Log_Flush();
		TerminateProcess(GetCurrentProcess(), 1);
	}

	s_bRaised = true;
	S30Log("[WORLD-EXTENT] world range +/-262144: %d sites in %d functions, %d constants, bitcoord %d bits\n",
		kNumSites, kNumFuncs, nCells, COORD_INTEGER_BITS + WORLD_EXTENT_SHIFT);
	return true;
}
