//=============================================================================//
//
// Purpose: m_classModsActive in the S30 wire shape (Array of 2 x Int64).
//
//=============================================================================//
#ifndef CLASS_MODS_WIRE_H
#define CLASS_MODS_WIRE_H

// Turns the DT_Player / DT_PlayerDecoy Int64 into a [template, array] pair; call
// from DTExtend_Apply before the flatten.
void ClassModsWire_Install(void** tables, int count);

#endif // CLASS_MODS_WIRE_H
