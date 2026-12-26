//=============================================================================//
//
// Purpose: extends resident animrig sequence lists on the S30 client before
// the virtual-model group binder walks them, so sequence indices match the
// dedi's for the same rows. The animrig and animseq replace callbacks report
// every head's publish and removal, so a list never keeps a head its pak freed.
//
//=============================================================================//
#include <windows.h>
#include <intrin.h>
#include <cstdint>
#include <string>
#include "thirdparty/detours/include/detours.h"
#include "public/rig_extend_core.h"
#include "rig_extend.h"
#include "datatable_disk.h"
#include "mods.h"
#include "pak_bounds.h"
#include "s30_log.h"
#include "s30_pattern.h"

// Group binder (vm, group, list): list = rig header + 0x10 { u16 external, u16 count, heads + 8 }.
static const char* const s_pszPatternBinder =
	"66 89 54 24 10 53 55 56 41 54 41 55 41 56 48 83 EC 38 48 8B 41 28 4D 8B F0 41 0F B7 70 02 48 8B D9 66 41 03 30 0F B7 69 02";
static const uintptr_t kBinderListOffset = 0x10;

typedef __int16 (*BindRigSeqs_t)(__int64 pVirtualModel, __int16 nGroup, __int64 pSeqList);
static BindRigSeqs_t v_BindRigSeqs = nullptr;

// Inside the asset lookup: "jz <take shared lock>" then the guid -> hash entry call. The binder
// runs while the rig's own pak is loading, and the full lookup waits for a guid's pak to finish,
// so a rig still loading there would wait on itself. Heads are read straight from the hash entry.
static const char* const s_pszPatternHashEntry =
	"45 85 FF 0F 84 ?? ?? ?? ?? 49 8B CC E8 ?? ?? ?? ?? 48 8B D8 48 85 F6 74 06 C7 06 FF FF FF FF 48 85 DB";
static const ptrdiff_t HASH_LOCK_JZ = 0x03;
static const ptrdiff_t HASH_ENTRY_CALL = 0x0C;
static const ptrdiff_t kTlsAssetLockHeld = 0x5C;

typedef void* (*HashEntryForGuid_t)(uint64_t guid);
static HashEntryForGuid_t v_HashEntryForGuid = nullptr;
static PSRWLOCK s_pAssetLock = nullptr;

static const uint8_t* RigExtend_Rel32(const uint8_t* pInsn, int nDispOffset, int nInsnLen)
{
	return pInsn + nInsnLen + *reinterpret_cast<const int32_t*>(pInsn + nDispOffset);
}

// The published header of a guid, or null; never waits for its pak.
static void* RigExtend_FindPublished(uint64_t guid)
{
	if (!v_HashEntryForGuid)
		return nullptr;
	const uint8_t* const pTls = *reinterpret_cast<uint8_t**>(__readgsqword(0x58));
	const bool bHeld = *reinterpret_cast<const int*>(pTls + kTlsAssetLockHeld) != 0;
	if (!bHeld)
		AcquireSRWLockShared(s_pAssetLock);
	void* const pEntry = v_HashEntryForGuid(guid);
	void* const pHead = pEntry ? *static_cast<void**>(pEntry) : nullptr;
	if (!bHeld)
		ReleaseSRWLockShared(s_pAssetLock);
	return pHead;
}

static CRigExtend s_rigExtend({ RigExtend_FindPublished, S30Log, S30Log, false });

static void RigExtend_LoadManifest(void)
{
	const std::string& root = S30Mods_InstallRoot();
	s_rigExtend.AddFile((root + "platform\\rig_extend.txt").c_str(), nullptr, false);
	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (!pMod || !pMod->enabled)
			continue;
		for (const std::string& file : pMod->rigExtendFiles)
			s_rigExtend.AddFile((root + file).c_str(), pMod->nameSpace.c_str(), true);
	}
}

static __int16 h_BindRigSeqs(__int64 pVirtualModel, __int16 nGroup, __int64 pSeqList)
{
	if (pSeqList)
		s_rigExtend.Apply(reinterpret_cast<void*>(pSeqList - kBinderListOffset));
	return v_BindRigSeqs(pVirtualModel, nGroup, pSeqList);
}

// Pak type bindings: the replace callback (+0x20) runs as (published head, source, old, guid)
// for every publish, in-place replace and removal; the source is null only when the last
// version goes, right before the engine frees the published head.
static const size_t kBindingStride = 0x50;
static const uint32_t kTypeHashMul = 0x10100C03u; // binding slot = (fourcc * mul) >> 24
static const ptrdiff_t kBindingReplace = 0x20;
static const uint32_t kTypeRig = 0x67697261; // 'arig'
static const uint32_t kTypeSeq = 0x71657361; // 'aseq'

typedef int64_t (*PakReplace_t)(void* pHead, void* pSource, void* pOld, uint64_t guid);
static bool s_bInstalled = false;
static PakReplace_t s_pfnRigReplace = nullptr;
static PakReplace_t s_pfnSeqReplace = nullptr;

static int64_t RigExtend_Replace(const PakReplace_t pfnOriginal, void* pHead, void* pSource, void* pOld, uint64_t guid)
{
	if (!pSource)
		s_rigExtend.OnRemoved(guid, pHead);
	const int64_t nResult = pfnOriginal(pHead, pSource, pOld, guid);
	if (pSource)
		s_rigExtend.OnPublished(guid, pHead);
	return nResult;
}

static int64_t h_RigReplace(void* pHead, void* pSource, void* pOld, uint64_t guid)
{
	return RigExtend_Replace(s_pfnRigReplace, pHead, pSource, pOld, guid);
}

static int64_t h_SeqReplace(void* pHead, void* pSource, void* pOld, uint64_t guid)
{
	return RigExtend_Replace(s_pfnSeqReplace, pHead, pSource, pOld, guid);
}

static void** RigExtend_ReplaceSlot(uint8_t* const pTypes, const uint32_t nType)
{
	uint8_t* const pBinding = pTypes + kBindingStride * ((nType * kTypeHashMul) >> 24);
	if (*reinterpret_cast<const uint32_t*>(pBinding) != nType)
		return nullptr;
	void** const ppReplace = reinterpret_cast<void**>(pBinding + kBindingReplace);
	return *ppReplace ? ppReplace : nullptr;
}

// Hooks both callbacks, then seeds what is already resident, so no publish is missed.
static bool RigExtend_TrackHeads(void)
{
	uint8_t* const pTypes = S30PakBounds_TypeTable();
	if (!pTypes)
		return false;
	void** const ppSeq = RigExtend_ReplaceSlot(pTypes, kTypeSeq);
	void** const ppRig = RigExtend_ReplaceSlot(pTypes, kTypeRig);
	if (!ppSeq || !ppRig)
		return false;
	s_pfnSeqReplace = reinterpret_cast<PakReplace_t>(*ppSeq);
	s_pfnRigReplace = reinterpret_cast<PakReplace_t>(*ppRig);
	InterlockedExchangePointer(ppSeq, reinterpret_cast<void*>(h_SeqReplace));
	InterlockedExchangePointer(ppRig, reinterpret_cast<void*>(h_RigReplace));
	s_rigExtend.TrackHeads();
	return true;
}

bool S30RigExtend_Install(void)
{
	int nMatches = 0;
	v_BindRigSeqs = reinterpret_cast<BindRigSeqs_t>(S30Pattern_FindUnique(s_pszPatternBinder, &nMatches));
	if (!v_BindRigSeqs)
	{
		S30Log("[RIG-EXTEND] group binder unresolved (%d matches) -- rig extension disabled\n", nMatches);
		return false;
	}

	int nHash = 0;
	const uint8_t* const pHash = S30Pattern_FindUnique(s_pszPatternHashEntry, &nHash);
	if (!pHash)
	{
		S30Log("[RIG-EXTEND] asset hash lookup unresolved (%d matches) -- rig extension disabled\n", nHash);
		return false;
	}
	const uint8_t* const pLockLea = RigExtend_Rel32(pHash + HASH_LOCK_JZ, 2, 6);
	if (pLockLea[0] != 0x48 || pLockLea[1] != 0x8D || pLockLea[2] != 0x0D)
	{
		S30Log("[RIG-EXTEND] asset lock lea not found at the lookup's lock branch -- rig extension disabled\n");
		return false;
	}
	s_pAssetLock = reinterpret_cast<PSRWLOCK>(const_cast<uint8_t*>(RigExtend_Rel32(pLockLea, 3, 7)));
	v_HashEntryForGuid = reinterpret_cast<HashEntryForGuid_t>(const_cast<uint8_t*>(RigExtend_Rel32(pHash + HASH_ENTRY_CALL, 1, 5)));

	RigExtend_LoadManifest();
	s_bInstalled = true;
	S30RigExtend_Poll();

	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(&reinterpret_cast<PVOID&>(v_BindRigSeqs), h_BindRigSeqs);
	const LONG nError = DetourTransactionCommit();
	S30Log("[RIG-EXTEND] group binder %s\n", nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}

// The engine registers the animrig/animseq bindings after this DLL installs; polled from the pak
// job frame until they exist, which is before any level pak loads.
void S30RigExtend_Poll(void)
{
	if (!s_bInstalled || s_rigExtend.IsTracked())
		return;
	if (RigExtend_TrackHeads())
		S30Log("[RIG-EXTEND] heads tracked through the pak replace callbacks\n");
}
