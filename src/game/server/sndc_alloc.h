//=============================================================================//
//
// Purpose: SNDC registration-layer hooks -- AllocateInternalVar, category bound,
// scriptNetCategories 7-entry copy so cats 5-6 do not OOB the 5-entry array.
//
//=============================================================================//
#ifndef SNDC_ALLOC_HOOK_H
#define SNDC_ALLOC_HOOK_H

#include "thirdparty/detours/include/idetour.h"

bool SNDC_ClientCatsExpanded(void);

// Slot limit and live registered count of a category's internal type
// (0 bool, 1 range, 2 int32, 3 time, 4 entity).
void SNDCAlloc_SetLimit(int nCategory, int nType, int nLimit);
int SNDCAlloc_RegisteredCount(int nCategory, int nType);

///////////////////////////////////////////////////////////////////////////////
class VSNDCAllocHook : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const;
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // SNDC_ALLOC_HOOK_H
