//=============================================================================//
//
// Purpose: re-encode world-coordinate SendProps for the raised world range.
// The client decodes with the SendProps the dedi transmits.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "public/worldsize.h"
#include "thirdparty/detours/include/detours.h"
#include "engine/world_extent.h"
#include "game/shared/dt_extend.h"
#include "game/shared/dt_extend_worldcoord.h"

#include <cstdint>
#include <cstring>

static constexpr uint32_t SP_HIGHLOWMUL = 0x50;
static constexpr uint32_t PRECALC_TABLE = 0x48;

static constexpr int DPT_INT = 0;
static constexpr int DPT_FLOAT = 1;
static constexpr int DPT_VECTOR = 2;
static constexpr int DPT_VECTORXY = 3;
static constexpr int DPT_ARRAY = 5;
static constexpr int DPT_DATATABLE = 10;

static constexpr int SPROP_COORD = 0x2;
static constexpr int SPROP_NOSCALE = 0x4;
static constexpr int SPROP_COORD_MP = 0x1000;
// Encodings that never read low/high/nBits.
static constexpr int SPROP_UNQUANTIZED = 0x2 | 0x4 | 0x20 | 0x200 | 0x1000 | 0x2000 | 0x4000 | 0x8000;

static constexpr int kStockCellBits = 6;
static constexpr int kMaxTreeDepth = 32;
static constexpr int kMaxDetailLines = 48;

static void (*v_BuildPrecalc)(void* precalc, unsigned char bServerSide) = nullptr;

struct WorldCoordStats_s
{
	int m_nCoord;
	int m_nRange;
	int m_nCell;
};

static int s_nDetailLines = 0;

static void WorldCoord_Detail(const char* pszTable, const char* pszProp, const char* pszWhat)
{
	if (s_nDetailLines >= kMaxDetailLines)
		return;
	++s_nDetailLines;
	DevMsg(eDLL_T::ENGINE, "[WORLD-COORD] %s.%s %s\n", pszTable ? pszTable : "?",
		ODP_StrLenSafe(pszProp, 96) > 0 ? pszProp : "?", pszWhat);
}

// Entity cells and the script mover's own cells (a seat or platform parented to a mover).
static const char* const s_cellPropNames[] =
{
	"m_cellX", "m_cellY", "m_cellZ",
	"m_moverNetworkCellX", "m_moverNetworkCellY", "m_moverNetworkCellZ",
};

static bool WorldCoord_IsCellProp(const char* const pszName)
{
	if (ODP_StrLenSafe(pszName, 32) <= 0)
		return false;
	for (const char* const pszCell : s_cellPropNames)
	{
		if (!strcmp(pszName, pszCell))
			return true;
	}
	return false;
}

static void WorldCoord_FixProp(uint8_t* const p, const char* const pszTable, WorldCoordStats_s& stats)
{
	const int nType = *reinterpret_cast<int*>(p + SP_TYPE);
	int& nFlags = *reinterpret_cast<int*>(p + SP_FLAGS);
	int& nBits = *reinterpret_cast<int*>(p + SP_NBITS);
	const char* const pszName = *reinterpret_cast<const char**>(p + SP_VARNAME);

	if (nType >= DPT_FLOAT && nType <= DPT_VECTORXY)
	{
		// Both carry a 16-bit integer part on the wire.
		if (nFlags & (SPROP_COORD | SPROP_COORD_MP))
		{
			nFlags = (nFlags & ~(SPROP_COORD | SPROP_COORD_MP)) | SPROP_NOSCALE;
			++stats.m_nCoord;
			WorldCoord_Detail(pszTable, pszName, "coord -> noscale");
			return;
		}
		if (nFlags & SPROP_UNQUANTIZED)
			return;

		float& flLow = *reinterpret_cast<float*>(p + SP_LOW);
		float& flHigh = *reinterpret_cast<float*>(p + SP_HIGH);
		const bool bStockSpan = flLow == -flHigh && (flHigh == MAX_COORD_FLOAT || flHigh == 2.0f * MAX_COORD_FLOAT);
		if (!bStockSpan || nBits <= 0 || nBits + WORLD_EXTENT_SHIFT > 32)
			return;

		constexpr float flScale = static_cast<float>(1 << WORLD_EXTENT_SHIFT);
		flLow *= flScale;
		flHigh *= flScale;
		nBits += WORLD_EXTENT_SHIFT;

		// Same derivation as the engine's SendProp constructor.
		const double flRange = static_cast<double>(flHigh) - static_cast<double>(flLow);
		const uint32_t nMax = nBits == 32 ? 0xFFFFFFFEu : (1u << nBits) - 1u;
		*reinterpret_cast<float*>(p + SP_HIGHLOWMUL) = flRange < 0.001
			? static_cast<float>(nMax)
			: static_cast<float>(static_cast<double>(nMax) / flRange);

		++stats.m_nRange;
		WorldCoord_Detail(pszTable, pszName, "range x4");
		return;
	}

	if (nType == DPT_INT && nBits == kStockCellBits && WorldCoord_IsCellProp(pszName))
	{
		nBits = kStockCellBits + WORLD_EXTENT_SHIFT;
		++stats.m_nCell;
		WorldCoord_Detail(pszTable, pszName, "cell bits 6 -> 8");
	}
}

// The client rides a zipline on these points; every other rope point is a raw
// float, and a quantized copy moves the whole line by up to a quarter unit.
static bool WorldCoord_IsRidePointTable(const char* const pszTable)
{
	return ODP_StrLenSafe(pszTable, 32) > 0 && !strcmp(pszTable, "m_ziplinePositions");
}

static void WorldCoord_FixTree(uint8_t* const table, const int nDepth, WorldCoordStats_s& stats)
{
	if (!table || nDepth > kMaxTreeDepth || !ODP_IsReadable(table, ST_NETTABLENAME + 8))
		return;

	uint8_t* const props = *reinterpret_cast<uint8_t**>(table + ST_PROPS);
	const int nProps = *reinterpret_cast<int*>(table + ST_NPROPS);
	if (!props || nProps <= 0 || nProps > 4096 || !ODP_IsReadable(props, static_cast<size_t>(nProps) * SP_SIZE))
		return;

	const char* const pszTable = *reinterpret_cast<const char**>(table + ST_NETTABLENAME);
	const bool bRidePoints = WorldCoord_IsRidePointTable(pszTable);
	for (int i = 0; i < nProps; ++i)
	{
		uint8_t* const p = props + static_cast<uint64_t>(i) * SP_SIZE;
		const int nType = *reinterpret_cast<int*>(p + SP_TYPE);
		if (nType == DPT_DATATABLE)
		{
			WorldCoord_FixTree(*reinterpret_cast<uint8_t**>(p + SP_CHILDTABLE), nDepth + 1, stats);
			continue;
		}
		if (nType == DPT_ARRAY)
		{
			uint8_t* const pElem = *reinterpret_cast<uint8_t**>(p + SP_ARRAYPROP);
			if (pElem && ODP_IsReadable(pElem, SP_SIZE))
				WorldCoord_FixProp(pElem, pszTable, stats);
			continue;
		}
		if (nType == DPT_VECTOR && bRidePoints)
		{
			*reinterpret_cast<int*>(p + SP_FLAGS) = SPROP_NOSCALE;
			*reinterpret_cast<int*>(p + SP_NBITS) = 0;
			++stats.m_nCoord;
			continue;
		}
		WorldCoord_FixProp(p, pszTable, stats);
	}
}

static void Hook_BuildPrecalc(void* const precalc, const unsigned char bServerSide)
{
	if (precalc && WorldExtent_IsRaised())
	{
		uint8_t* const table = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(precalc) + PRECALC_TABLE);
		WorldCoordStats_s stats = {};
		WorldCoord_FixTree(table, 0, stats);
		if (stats.m_nCoord || stats.m_nRange || stats.m_nCell)
		{
			const char* const pszTable = table && ODP_IsReadable(table, ST_NETTABLENAME + 8)
				? *reinterpret_cast<const char**>(table + ST_NETTABLENAME) : nullptr;
			Msg(eDLL_T::ENGINE, "[WORLD-COORD] %s: %d coord, %d range, %d cell\n",
				pszTable ? pszTable : "?", stats.m_nCoord, stats.m_nRange, stats.m_nCell);
		}
	}
	v_BuildPrecalc(precalc, bServerSide);
}

//-----------------------------------------------------------------------------
void VWorldCoordProps::GetAdr(void) const
{
	LogFunAdr("SendTable_BuildPrecalc (world coord)", v_BuildPrecalc);
}

void VWorldCoordProps::Detour(const bool bAttach) const
{
	// A private copy: the SDK calls v_SendTable_BuildPrecalc directly for the
	// tables it rebuilds, and those calls must enter this hook too.
	if (bAttach && !v_BuildPrecalc)
		v_BuildPrecalc = v_SendTable_BuildPrecalc;
	if (!v_BuildPrecalc)
	{
		if (bAttach)
			Warning(eDLL_T::ENGINE, "[WORLD-COORD] SendTable_BuildPrecalc unresolved -- SendProps stay stock\n");
		return;
	}
	DetourSetup(&v_BuildPrecalc, &Hook_BuildPrecalc, bAttach);
}
