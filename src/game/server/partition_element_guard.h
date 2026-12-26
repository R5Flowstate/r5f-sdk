//=============================================================================//
//
// Purpose: spatial-partition element guard: partition queries skip an
// element whose entity is gone and report the class it was freed as.
//
//=============================================================================//
#ifndef PARTITION_ELEMENT_GUARD_H
#define PARTITION_ELEMENT_GUARD_H

#include "thirdparty/detours/include/idetour.h"

// Reports an insert into a partition record that is on the free list.
// False when the insert must not run: handle 0 is "no record", and inserting it links the null record into the tree.
bool PartitionGuard_CheckInsert(void* pPartition, uint32_t nHandle, void* pRet);
// Lists an upserted record under the element it holds.
void PartitionGuard_OnInserted(void* pPartition, uint32_t nHandle);

///////////////////////////////////////////////////////////////////////////////
class VPartitionElementGuard : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // PARTITION_ELEMENT_GUARD_H
