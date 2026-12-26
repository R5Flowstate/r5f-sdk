//=============================================================================//
//
// Purpose: Load a pak without paying for its UI images in the atlas.
//
// A BR map pak carries a 4096x4096 fullmap uiia that holds ~17,700 atlas
// tiles for as long as the pak is resident, so two such paks loaded at once
// exhaust the BC1 atlas and the engine fatals with "UI images ran out of
// room". A pak marked here has every uiia clamped to 1x1 before the engine's
// load handler runs: the asset still gets a real allocation, upload, and
// unload, it just costs one tile and draws as a 1x1 image.
//
//=============================================================================//

#include "core/stdafx.h"
#include "core/logdef.h"
#include "tier0/dbg.h"
#include "tier0/memaddr.h"
#include "tier0/module.h"
#include "tier0/threadtools.h"
#include "rpak_observe.h"
#include "pakparse.h"
#include "tier0/memvalidate.h"
#include "tier1/convar.h"
#include "ui_image_skip.h"
#include <unordered_set>

static constexpr int kMaxNoUiPaks = 16;
static char s_szNoUiPaks[kMaxNoUiPaks][64] = {};
static CThreadFastMutex s_noUiMutex;
static volatile LONG s_nStubbed = 0;

static const char* PakBaseName(const char* psz)
{
	const char* pszBase = psz;
	for (const char* p = psz; *p; ++p)
	{
		if (*p == '\\' || *p == '/')
			pszBase = p + 1;
	}
	return pszBase;
}

bool UIImageSkip_MarkPak(const char* pszPakName)
{
	if (!pszPakName || !pszPakName[0])
		return false;
	pszPakName = PakBaseName(pszPakName);
	if (strlen(pszPakName) >= sizeof(s_szNoUiPaks[0]))
		return false;

	AUTO_LOCK(s_noUiMutex);
	int nFree = -1;
	for (int i = 0; i < kMaxNoUiPaks; ++i)
	{
		if (!s_szNoUiPaks[i][0])
		{
			if (nFree < 0)
				nFree = i;
			continue;
		}
		if (_stricmp(s_szNoUiPaks[i], pszPakName) == 0)
			return true;
	}
	if (nFree < 0)
		return false;
	strncpy(s_szNoUiPaks[nFree], pszPakName, sizeof(s_szNoUiPaks[nFree]) - 1);
	s_szNoUiPaks[nFree][sizeof(s_szNoUiPaks[nFree]) - 1] = '\0';
	return true;
}

void UIImageSkip_UnmarkPak(const char* pszPakName)
{
	if (!pszPakName)
		return;
	pszPakName = PakBaseName(pszPakName);
	AUTO_LOCK(s_noUiMutex);
	for (int i = 0; i < kMaxNoUiPaks; ++i)
	{
		if (s_szNoUiPaks[i][0] && _stricmp(s_szNoUiPaks[i], pszPakName) == 0)
			s_szNoUiPaks[i][0] = '\0';
	}
}

static bool UIImageSkip_IsMarked(const char* pszPakName)
{
	if (!pszPakName)
		return false;
	pszPakName = PakBaseName(pszPakName);
	AUTO_LOCK(s_noUiMutex);
	for (int i = 0; i < kMaxNoUiPaks; ++i)
	{
		if (s_szNoUiPaks[i][0] && _stricmp(s_szNoUiPaks[i], pszPakName) == 0)
			return true;
	}
	return false;
}

static const char* UIImageSkip_PakName(int pakHandle)
{
	const uintptr_t base = Pak_GetSlotBase_S21();
	if (!base)
		return nullptr;
	const uintptr_t slot = base + static_cast<uintptr_t>(pakHandle & 0x1FF) * kS21_PakSlotStride;
	return *reinterpret_cast<const char**>(slot + kS21_PakSlot_Name);
}

static const void* UIImage_PakCandidate(const uintptr_t candidate, const int pakHandle)
{
	if (candidate < 0x10000ull || (candidate & 7ull) != 0)
		return nullptr;
	if (candidate >= 0x0000800000000000ull)
		return nullptr;

	const uint8_t* const bytes = reinterpret_cast<const uint8_t*>(candidate);
	if (!Mem_IsReadable(bytes + kS21Pak_PakIdOffset, sizeof(int)))
		return nullptr;

	const int id = *reinterpret_cast<const int*>(bytes + kS21Pak_PakIdOffset);
	if ((id & 0x1FF) != (pakHandle & 0x1FF))
		return nullptr;

	return reinterpret_cast<const void*>(candidate);
}

static bool UIImage_PageHolds(const void* const pak, const uint8_t* const data, const size_t nNeed)
{
	if (!pak || !data || !nNeed)
		return false;

	const uint8_t* const pakBytes = reinterpret_cast<const uint8_t*>(pak);
	if (!Mem_IsReadable(pakBytes + kS21Pak_HeaderOffset + 0x4E, sizeof(uint16_t))
		|| !Mem_IsReadable(pakBytes + kS21Pak_MemPageBuffersOffset, sizeof(void*))
		|| !Mem_IsReadable(pakBytes + kS21Pak_PageHeadersOffset, sizeof(void*)))
		return false;

	const uint32_t nPages = Pak_S21GetPageCount(pak);
	if (!nPages)
		return false;

	const uint8_t* const* const pages = *reinterpret_cast<const uint8_t* const* const*>(
		pakBytes + kS21Pak_MemPageBuffersOffset);
	const PakPageHeader_s* const headers = *reinterpret_cast<const PakPageHeader_s* const*>(
		pakBytes + kS21Pak_PageHeadersOffset);
	if (!pages || !headers)
		return false;
	if (!Mem_IsReadable(pages, sizeof(void*) * nPages)
		|| !Mem_IsReadable(headers, sizeof(PakPageHeader_s) * nPages))
		return false;

	const uintptr_t addr = reinterpret_cast<uintptr_t>(data);
	for (uint32_t i = 0; i < nPages; ++i)
	{
		const uint8_t* const page = pages[i];
		if (!page)
			continue;

		const uintptr_t base = reinterpret_cast<uintptr_t>(page);
		if (addr < base)
			continue;

		const uint64_t off = static_cast<uint64_t>(addr - base);
		const uint64_t nSize = headers[i].dataSize;
		if (off > nSize || nSize - off < nNeed)
			continue;

		return true;
	}

	return false;
}

static const void* s_uiPak = nullptr;
static int s_uiPakHandle = 0;

static bool UIImage_DataCovered(const int pakHandle, const uint8_t* const data, const void* const asset)
{
	if (s_uiPak && s_uiPakHandle == pakHandle && UIImage_PageHolds(s_uiPak, data, 40))
		return true;

	const void* const noted = Pak_S21PakForHandle(pakHandle);
	if (noted && UIImage_PageHolds(noted, data, 40))
	{
		s_uiPak = noted;
		s_uiPakHandle = pakHandle;
		return true;
	}

	const void* const direct = UIImage_PakCandidate(reinterpret_cast<uintptr_t>(asset), pakHandle);
	if (direct && UIImage_PageHolds(direct, data, 40))
	{
		s_uiPak = direct;
		s_uiPakHandle = pakHandle;
		return true;
	}

	const uintptr_t table = Pak_GetSlotBase_S21();
	if (!table)
		return false;

	const uintptr_t slot = table + static_cast<uintptr_t>(pakHandle & 0x1FF) * kS21_PakSlotStride;
	for (size_t off = 0; off + sizeof(uintptr_t) <= kS21_PakSlotStride; off += sizeof(uintptr_t))
	{
		const void* const cand = UIImage_PakCandidate(
			*reinterpret_cast<const uintptr_t*>(slot + off), pakHandle);
		if (!cand || !UIImage_PageHolds(cand, data, 40))
			continue;

		s_uiPak = cand;
		s_uiPakHandle = pakHandle;
		return true;
	}

	return false;
}

static void Hook_UIImage_Load(unsigned char* hdr, unsigned char* data, int pakHandle, void* asset)
{
	const char* const pszPak = UIImageSkip_PakName(pakHandle);
	if (hdr && data && UIImageSkip_IsMarked(pszPak))
	{
		if (!UIImage_DataCovered(pakHandle, data, asset))
		{
			static bool s_bLoggedShort = false;
			if (!s_bLoggedShort)
			{
				s_bLoggedShort = true;
				Warning(eDLL_T::RTECH,
					"[UI-SKIP] '%s': uiia data page does not hold the dim fields; left unstubbed\n",
					pszPak ? pszPak : "?");
			}
		}
		else
		{
			// Header dims are the layout rect; data +32..+38 are hi/lo stored dims,
			// which set the tile grid the handler allocates and uploads. A mixed
			// (class 3) image indexes a per-tile table whose first entry need not
			// be a data tile, so the stub is always read as one plain BC1 tile.
			uint16_t* const pFlags = reinterpret_cast<uint16_t*>(hdr + 18);
			const uint16_t nFlags = *pFlags;
			const uint16_t nW = *reinterpret_cast<uint16_t*>(data + 32);
			const uint16_t nH = *reinterpret_cast<uint16_t*>(data + 34);
			*pFlags = (nFlags & ~3) | 1;
			*reinterpret_cast<uint16_t*>(hdr + 24) = 1;
			*reinterpret_cast<uint16_t*>(hdr + 26) = 1;
			for (int off = 32; off <= 38; off += 2)
				*reinterpret_cast<uint16_t*>(data + off) = 1;

			const LONG n = InterlockedIncrement(&s_nStubbed);
			if (n <= 32)
			{
				Msg(eDLL_T::RTECH, "[UI-SKIP] '%s': uiia %ux%u flags 0x%X -> 1x1 BC1 stub\n",
					pszPak, nW, nH, nFlags);
			}
		}
	}
	v_UIImage_Load_S21(hdr, data, pakHandle, asset);
}

void VUIImageSkipS21::GetFun(void) const
{
	// uiia load handler: bumps the cache generation, takes the cache SRW
	// lock, then memcmp's the owning slot's name against "ui.rpak".
	Module_FindPattern(g_GameDll,
		"48 89 5C 24 ?? 4C 89 4C 24 ?? 55 56 57 41 54 41 55 41 56 41 57 "
		"48 83 EC 30 FF 05 ?? ?? ?? ?? 48 8B D9 48 8B 0D ?? ?? ?? ?? 45 8B F0 "
		"48 81 C1 F0 01 00 00 48 8B F2 FF 15 ?? ?? ?? ?? 41 8B C6 "
		"4C 8D 0D ?? ?? ?? ?? 25 FF 01 00 00")
		.GetPtr(v_UIImage_Load_S21);

	if (!v_UIImage_Load_S21)
		Warning(eDLL_T::RTECH, "[UI-SKIP] uiia load handler pattern unresolved -- pak_requestload_noui disabled\n");
}

void VUIImageSkipS21::Detour(const bool bAttach) const
{
	if (v_UIImage_Load_S21)
		DetourSetup(&v_UIImage_Load_S21, &Hook_UIImage_Load, bAttach);
}

//-----------------------------------------------------------------------------
// RUI image misses: every name that falls back to the "missing" image, once.
//-----------------------------------------------------------------------------
static ConVar ui_image_miss_log("ui_image_miss_log", "0", FCVAR_DEVELOPMENTONLY | FCVAR_ACCESSIBLE_FROM_THREADS,
	"Log each RUI image name that resolves to the missing image (once per name).");

static constexpr size_t kMaxLoggedMisses = 512;
static std::unordered_set<uint64_t> s_loggedMisses;
static CThreadFastMutex s_missMutex;

static __int64 Hook_UIImage_Resolve(void* ctx, const char* pszName, unsigned __int64 guid)
{
	const __int64 result = v_UIImage_Resolve_S21(ctx, pszName, guid);

	if (!ui_image_miss_log.GetBool() || !pszName || !pszName[0] || !g_pUIImageMissingIdx_S21)
		return result;
	if (static_cast<short>(result) != *g_pUIImageMissingIdx_S21 || strcmp(pszName, "missing") == 0)
		return result;

	uint64_t key = 14695981039346656037ull;
	for (const char* p = pszName; *p; ++p)
		key = (key ^ static_cast<unsigned char>(*p)) * 1099511628211ull;

	{
		AUTO_LOCK(s_missMutex);
		if (s_loggedMisses.size() >= kMaxLoggedMisses || !s_loggedMisses.insert(key).second)
			return result;
	}
	Warning(eDLL_T::RTECH, "[UI-IMG-MISS] '%s' guid=0x%016llX -> missing image\n", pszName, guid);
	return result;
}

void VUIImageMissLog::GetFun(void) const
{
	// Image resolve: empty-name check, name -> GUID when none is passed, asset
	// lookup, then the recursive "missing" fallback whose index lands in a word global.
	CMemory fn = Module_FindPattern(g_GameDll,
		"48 89 5C 24 ?? 57 48 83 EC 20 80 3A 00 49 8B C0 48 8B DA 48 8B F9 74 ?? "
		"48 85 C0 75 ?? 48 8B CA E8 ?? ?? ?? ?? 33 D2 48 8B C8 E8 ?? ?? ?? ?? "
		"48 85 C0 75 ?? 0F B6 13");
	fn.GetPtr(v_UIImage_Resolve_S21);

	// +0x6B: mov word ptr [missingIdx], ax
	if (v_UIImage_Resolve_S21 && fn.Offset(0x6B).CheckOpCodes({ 0x66, 0x89, 0x05 }))
		g_pUIImageMissingIdx_S21 = fn.Offset(0x6B).ResolveRelativeAddress(3, 7).RCast<short*>();

	if (!v_UIImage_Resolve_S21 || !g_pUIImageMissingIdx_S21)
		Warning(eDLL_T::RTECH, "[UI-IMG-MISS] image resolve pattern unresolved -- miss log disabled\n");
}

void VUIImageMissLog::Detour(const bool bAttach) const
{
	if (v_UIImage_Resolve_S21 && g_pUIImageMissingIdx_S21)
		DetourSetup(&v_UIImage_Resolve_S21, &Hook_UIImage_Resolve, bAttach);
}
