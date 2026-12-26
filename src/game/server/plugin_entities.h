//=============================================================================//
//
// Purpose: server entity access for plugins.
//
//=============================================================================//
#ifndef PLUGIN_ENTITIES_H
#define PLUGIN_ENTITIES_H

inline int32_t (__fastcall* v_ServerEntity_SetHealth)(void* pEntity, int32_t nHealth) = nullptr;

///////////////////////////////////////////////////////////////////////////////
class VPluginEntities : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("ServerEntity_SetHealth", v_ServerEntity_SetHealth);
	}
	// Resolved at boot: a first-call scan inside a plugin callback overruns its frame budget.
	virtual void GetFun(void) const
	{
		Module_FindPattern(g_GameDll, "48 89 5C 24 ?? 57 48 81 EC ?? ?? ?? ?? 8B DA").GetPtr(v_ServerEntity_SetHealth);
		if (!v_ServerEntity_SetHealth)
			Warning(eDLL_T::SERVER, "[PLUGIN] entity health setter unresolved -- ent_set_health is off\n");
	}
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const { NOTE_UNUSED(bAttach); }
};
///////////////////////////////////////////////////////////////////////////////

#endif // PLUGIN_ENTITIES_H
