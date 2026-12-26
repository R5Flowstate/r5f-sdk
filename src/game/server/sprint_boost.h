#ifndef SPRINT_BOOST_H
#define SPRINT_BOOST_H

#include "thirdparty/detours/include/idetour.h"

class CPlayer;

///////////////////////////////////////////////////////////////////////////////
class VSprintBoost : public IDetour
{
	virtual void GetAdr(void) const;
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // SPRINT_BOOST_H
