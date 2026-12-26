//=============================================================================//
//
// Purpose: Map breachable glass on the dedi.
// The client builds each pane from the map ent lump on its own and reads the
// pane health from a networked breachable_glass_manager. The dedi spawns each
// pane as a never-transmitted func_brush for collision, keeps the health in
// the manager, and the server script applies damage, break and restore.
//
//=============================================================================//
#ifndef BREACHABLE_GLASS_H
#define BREACHABLE_GLASS_H

#include <cstdint>
#include "vscript/languages/squirrel_re/include/squirrel.h"

struct ClonePool;

constexpr int BREACHABLE_GLASS_MAX_MANAGERS = 8;
constexpr int BREACHABLE_GLASS_PANES_PER_MANAGER = 100;

void BreachableGlass_OnDispatchSpawn(uintptr_t entity);
void BreachableGlass_LevelShutdown(void);

// Flat DT_BreachableGlassManager: m_realmsBitMask, m_iHealths[100], m_managerIdx (S30 client order).
bool BreachableGlass_BuildManagerWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** tables, int count);

// An inline array prop (flag 0x100) whose elements are plain ints; the donor for flat array props.
const uint8_t* BreachableGlass_FindInlineArrayDonor(void** tables, int count);

// DT_DynamicBreachableGlass: base-class table, m_iHealth (skipped when the base already networks it), m_deathTime, m_shape.
bool BreachableGlass_BuildDynamicWrapper(uint8_t* wrapperRoot, uint8_t* parentWrapper, ClonePool& pool,
	void** tables, int count);

// Entity methods: manager.RegisterBreachableGlassManager( int idx ), ent.IsBreachableGlassPane().
SQRESULT Script_RegisterBreachableGlassManager(HSQUIRRELVM v);
SQRESULT Script_IsBreachableGlassPane(HSQUIRRELVM v);
SQRESULT Script_IsBreachableGlass(HSQUIRRELVM v);
SQRESULT Script_IsDynamicBreachableGlass(HSQUIRRELVM v);
SQRESULT Script_GetBreachGlassShape(HSQUIRRELVM v);
SQRESULT Script_GetBreachGlassOriginalAngles(HSQUIRRELVM v);
SQRESULT Script_GetBreachGlassNormal(HSQUIRRELVM v);
SQRESULT Script_GetDynamicBreachGlassShape(HSQUIRRELVM v);
SQRESULT Script_GetDynamicBreachGlassNormal(HSQUIRRELVM v);
// Globals: BreachableGlass_SetPaneHealth( int managedId, int health ), BreachableGlass_GetPaneHealth( int managedId ).
SQRESULT ServerScript_BreachableGlass_SetPaneHealth(HSQUIRRELVM v);
SQRESULT ServerScript_BreachableGlass_GetPaneHealth(HSQUIRRELVM v);
SQRESULT ServerScript_BreachableGlass_RegisterPaneGeometry(HSQUIRRELVM v);
SQRESULT ServerScript_BreachableGlass_SetDynamicState(HSQUIRRELVM v);
SQRESULT ServerScript_GetBreachGlassInSphere(HSQUIRRELVM v);
SQRESULT ServerScript_BreachGlass_UpdateTunings(HSQUIRRELVM v);

#endif // BREACHABLE_GLASS_H
