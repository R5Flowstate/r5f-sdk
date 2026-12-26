//=============================================================================//
//
// Purpose: rig_extend.h implementation. The virtual-model group binder is
// hooked so a listed rig's sequence list is extended before the binder walks
// it (public/rig_extend_core.h).
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/dbg.h"
#include "tier0/memaddr.h"
#include "tier0/module.h"
#include "tier1/convar.h"
#include "rig_extend.h"
#if defined(CLIENT_DLL)
#include "rtech/pak/rpak_observe.h"
#else
#include "rtech/pak/pakstate.h"
#endif // CLIENT_DLL

#include "pluginsystem/modsystem.h"
#include "public/rig_extend_core.h"

static ConVar sdk_rig_extend("sdk_rig_extend", "1", FCVAR_RELEASE,
	"Append or substitute platform/rig_extend.txt and mod RigExtend sequences on resident animrigs. 0 = off.");

static void* RigExtend_FindHead(const uint64_t guid)
{
#if defined(CLIENT_DLL)
	return Pak_FindInstalledHead_S21(guid);
#else
	return Pak_FindLoadedHead(guid);
#endif // CLIENT_DLL
}

static void RigExtend_Msg(const char* const pszFormat, ...)
{
	char buf[1024];
	va_list args;
	va_start(args, pszFormat);
	V_vsnprintf(buf, sizeof(buf), pszFormat, args);
	va_end(args);
	Msg(eDLL_T::ENGINE, "%s", buf);
}

static void RigExtend_Warn(const char* const pszFormat, ...)
{
	char buf[1024];
	va_list args;
	va_start(args, pszFormat);
	V_vsnprintf(buf, sizeof(buf), pszFormat, args);
	va_end(args);
	Warning(eDLL_T::ENGINE, "%s", buf);
}

#if defined(CLIENT_DLL)
// S21 arig header: u16 externalCount +0x10, u16 count +0x12, heads +0x18.
static CRigExtend s_rigExtend({ RigExtend_FindHead, RigExtend_Msg, RigExtend_Warn, false });
#else
// dedi arig header: u32 +0x10, u32 count +0x14, heads +0x18.
static CRigExtend s_rigExtend({ RigExtend_FindHead, RigExtend_Msg, RigExtend_Warn, true });
#endif // CLIENT_DLL
static constexpr uintptr_t kBinderListOffset = 0x10;
static std::once_flag s_manifestOnce;

static void RigExtend_LoadManifest(void)
{
	std::call_once(s_manifestOnce, []()
	{
		s_rigExtend.AddFile("platform/rig_extend.txt", nullptr, false);

		std::vector<ModRigExtendFile_t> files;
		ModSystem_CollectRigExtendFiles(files);
		for (const ModRigExtendFile_t& file : files)
			s_rigExtend.AddFile(file.path.c_str(), file.nameSpace.c_str(), true);
	});
}

static void RigExtend_Apply(void* const pRigHead)
{
	s_rigExtend.Apply(pRigHead);
}

#if defined(CLIENT_DLL)
typedef __int16(__fastcall* PFN_BindRigSeqs)(__int64 pVirtualModel, __int16 group, __int64 pSeqList);
static PFN_BindRigSeqs v_BindRigSeqs = nullptr;

static __int16 __fastcall Hook_BindRigSeqs(__int64 pVirtualModel, __int16 group, __int64 pSeqList)
{
	if (sdk_rig_extend.GetBool() && pSeqList)
	{
		RigExtend_LoadManifest();
		RigExtend_Apply(reinterpret_cast<void*>(pSeqList - kBinderListOffset));
	}
	return v_BindRigSeqs(pVirtualModel, group, pSeqList);
}
#else
typedef __int64(__fastcall* PFN_BindRigSeqs)(__int64 pVirtualModel, int group, __int64 pSeqList);
static PFN_BindRigSeqs v_BindRigSeqs = nullptr;

static __int64 __fastcall Hook_BindRigSeqs(__int64 pVirtualModel, int group, __int64 pSeqList)
{
	if (sdk_rig_extend.GetBool() && pSeqList)
	{
		RigExtend_LoadManifest();
		RigExtend_Apply(reinterpret_cast<void*>(pSeqList - kBinderListOffset));
	}
	return v_BindRigSeqs(pVirtualModel, group, pSeqList);
}
#endif // CLIENT_DLL

void VRigExtend::GetAdr(void) const
{
	LogFunAdr("VirtualModel_BindRigSeqs", v_BindRigSeqs);
}

void VRigExtend::GetFun(void) const
{
#if defined(CLIENT_DLL)
	// Virtual-model group binder: takes the rig header's sequence list (+0x10)
	// and appends its entries to the model's sequence table.
	Module_FindPattern(g_GameDll,
		"66 89 54 24 10 53 56 41 54 41 55 41 56 41 57 48 83 EC 48 48 8B 41 28 4D 8B F0 45 0F B7 78 02 48 8B D9 66 45 03 38")
		.GetPtr(v_BindRigSeqs);
#else
	Module_FindPattern(g_GameDll,
		"48 8B C4 4C 89 40 18 89 50 10 48 89 48 08 56 41 54 41 55 41 57 48 83 EC 78 4C 63 79 20 4C 8B E9 48 89 58 D8 48 8B 59 68")
		.GetPtr(v_BindRigSeqs);
#endif // CLIENT_DLL
	if (!v_BindRigSeqs)
		Warning(eDLL_T::ENGINE, "[RIG-EXTEND] virtual-model group binder pattern unresolved -- rig extension disabled\n");
}

void VRigExtend::Detour(const bool bAttach) const
{
	if (v_BindRigSeqs)
		DetourSetup(&v_BindRigSeqs, &Hook_BindRigSeqs, bAttach);
}
