//=============================================================================//
// 
// Purpose: Script-side ModSystem implementation
// 
//=============================================================================//
#include "pluginsystem/modsystem.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "game/shared/vscript_shared.h"
#include <string>
#if defined(CLIENT_DLL)
#include "vscript/vsquirrel_s21.h"
#endif

// The S21 SQVM keeps its shared state at +0x50 and has no _scriptvm slot, so the
// dedi v->GetScriptVM() walk lands on a null pointer and every accessor built on it
// faults. Take the context from the S21 VM-type byte and the instance the Init
// hook recorded for it.
static CSquirrelVM* ModSystem_ResolveScriptVM(HSQUIRRELVM v, SQCONTEXT* const pContext)
{
	*pContext = SQCONTEXT::NONE;

#if defined(CLIENT_DLL)
	switch (SQVM_GetVMType_S21(v))
	{
	case eDLL_T::SCRIPT_CLIENT:
		*pContext = SQCONTEXT::CLIENT;
		return g_pClientScript;
	case eDLL_T::SCRIPT_UI:
		*pContext = SQCONTEXT::UI;
		return g_pUIScript;
	default:
		return nullptr;
	}
#else
	CSquirrelVM* const s = v ? v->GetScriptVM() : nullptr;

	if (s)
		*pContext = s->GetContext();

	return s;
#endif
}

// Runs <prefix>_<mod id>_<pszEntry>() for every enabled mod with scripts, in load order.
static SQRESULT ModSystem_RunEntryPoints(HSQUIRRELVM v, const char* const pszEntry, bool (&bRunning)[4])
{
	if (!ModSystem()->IsEnabled())
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);

	SQCONTEXT context = SQCONTEXT::NONE;
	CSquirrelVM* const s = ModSystem_ResolveScriptVM(v, &context);

	if (!s || context == SQCONTEXT::NONE)
	{
		Warning(eDLL_T::MODSYSTEM,
			"[MOD-CB] no script VM for this context; mod entry points skipped\n");
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}

	// An entry point that calls back in here would recurse under the list lock.
	const int nCtx = static_cast<int>(context) & 3;
	if (bRunning[nCtx])
	{
		Warning(eDLL_T::MODSYSTEM, "[MOD-CB] %s callbacks re-entered; ignored\n", pszEntry);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	bRunning[nCtx] = true;

	ModSystem()->LockModList();

	FOR_EACH_VEC(ModSystem()->GetResolvedModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetResolvedModList()[i];

		if (!mod->IsEnabled())
			continue;

		if (!mod->hasPrecompiledScripts)
			continue;

		const CUtlString& modIdNormalized = ModSystem()->GetNormalizedModID(mod);
		CUtlString modCodeCBName;

		modCodeCBName.Format("%s_%s_%s", Script_GetCodeCallbackPrefixForContext(context), modIdNormalized.String(), pszEntry);
		HSCRIPT modCodeCB = s->FindFunction(modCodeCBName.String(), "void functionref()", NULL);

		if (!modCodeCB)
		{
			// The entry point is optional: wraps and other VMs' scripts need none.
			DevMsg(eDLL_T::MODSYSTEM, "[MOD-CB] '%s' has no %s() in this VM\n",
				mod->id.String(), modCodeCBName.String());

			continue;
		}

		// Not freed on purpose. FindFunction returns engine-allocated memory;
		// free() through the wrong CRT corrupts the heap.
		if (s->ExecuteFunction(modCodeCB, nullptr, 0, nullptr, NULL) == SCRIPT_ERROR)
		{
			Warning(eDLL_T::MODSYSTEM, "Mod '%s'(\"%s\") entry point \"%s()\" raised an error\n",
				mod->name.String(), mod->id.String(), modCodeCBName.String());
		}
	}

	ModSystem()->UnlockModList();
	bRunning[nCtx] = false;
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

// ModInit: as remote functions start registering (netvars, remote functions, damage sources).
static SQRESULT SharedScript_ModSystem_RunCallbacks(HSQUIRRELVM v)
{
	static bool s_bRunning[4] = {};
	return ModSystem_RunEntryPoints(v, "ModInit", s_bRunning);
}

// ModPostInit: after the stock shared/server/client inits, before remote function registration closes.
static SQRESULT SharedScript_ModSystem_RunPostInitCallbacks(HSQUIRRELVM v)
{
	static bool s_bRunning[4] = {};
	return ModSystem_RunEntryPoints(v, "ModPostInit", s_bRunning);
}

// A container returned through "var" or "array< table >" reaches script as an int,
// so each mod travels as one delimited record in an array< string > instead.
// The separator is stripped from values so a field can never split a record.
static constexpr char kModRecordSep = '|';

static void ModSystem_AppendRecordField(std::string& rec, const char* const pszValue)
{
	if (!rec.empty())
		rec += kModRecordSep;

	for (const char* p = pszValue ? pszValue : ""; *p; ++p)
	{
		const char c = *p;
		rec += (c == kModRecordSep || c == '\n' || c == '\r') ? ' ' : c;
	}
}

static SQRESULT SharedScript_GetInstalledMods(HSQUIRRELVM v)
{
	sq_newarray(v, 0);

	if (!ModSystem()->IsEnabled())
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);

	ModSystem()->LockModList();

	FOR_EACH_VEC(ModSystem()->GetModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetModList()[i];

		if (!mod)
			continue;

		char szOrder[16];
		V_snprintf(szOrder, sizeof(szOrder), "%d", mod->loadOrder);

		std::string rec;
		ModSystem_AppendRecordField(rec, mod->id.String());
		ModSystem_AppendRecordField(rec, mod->name.String());
		ModSystem_AppendRecordField(rec, mod->version.String());
		ModSystem_AppendRecordField(rec, mod->author.String());
		ModSystem_AppendRecordField(rec, ModSystem_RealmToString(mod->realm));
		ModSystem_AppendRecordField(rec, ModSystem_StateToString(mod->state));
		ModSystem_AppendRecordField(rec, mod->IsEnabled() ? "1" : "0");
		ModSystem_AppendRecordField(rec, mod->hasScripts ? "1" : "0");
		ModSystem_AppendRecordField(rec, szOrder);

		sq_pushstring(v, rec.c_str(), (SQInteger)rec.length());
		sq_arrayappend(v, -2);
	}

	ModSystem()->UnlockModList();
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT SharedScript_GetModItemFlavors(HSQUIRRELVM v)
{
	const SQChar* pszRoot = nullptr;
	sq_getstring(v, 2, &pszRoot);
	sq_newarray(v, 0);

	if (!pszRoot || !ModSystem()->IsEnabled())
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);

	std::vector<ModItemFlavorEntry_t> flavors;
	ModSystem_CollectItemFlavors(flavors);

	for (const ModItemFlavorEntry_t& flavor : flavors)
	{
		if (flavor.root != pszRoot)
			continue;
		const std::string rec = flavor.path + "|" + std::to_string(flavor.id);
		sq_pushstring(v, rec.c_str(), (SQInteger)rec.length());
		sq_arrayappend(v, -2);
	}

	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

void Script_RegisterModSystemFunctions(CSquirrelVM* const s)
{
	DEFINE_SHARED_SCRIPTFUNC_NAMED(s, ModSystem_RunCallbacks, "Initiates the code callbacks for all mods registered by the modsystem", "void", "", false);
	DEFINE_SHARED_SCRIPTFUNC_NAMED(s, ModSystem_RunPostInitCallbacks, "Runs each enabled mod's <prefix>_<id>_ModPostInit after the stock inits", "void", "", false);
	DEFINE_SHARED_SCRIPTFUNC_NAMED(s, GetInstalledMods, "Returns each installed mod as one '|' delimited record: id|name|version|author|realm|state|enabled|hasScripts|order", "array< string >", "", false);
	DEFINE_SHARED_SCRIPTFUNC_NAMED(s, GetModItemFlavors, "'<settings asset path>|<unique id>' for each item flavor enabled mods add to a base_itemflavors root, in mod load order", "array< string >", "string root", false);
}
