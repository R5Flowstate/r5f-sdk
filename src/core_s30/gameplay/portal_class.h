#ifndef CORE_S30_PORTAL_CLASS_S30_H
#define CORE_S30_PORTAL_CLASS_S30_H
//=============================================================================//
//
// Purpose: client class for the server's CProp_Portal entity. The class is a
// copy of the CDynamicProp client class with five portal fields appended to its
// receive table, linked into the engine's client class list.
//
//=============================================================================//

// Scene view slots that carry the see-through image of a portal's colour. The blue and orange face
// materials bind these slots (portal_surface).
constexpr int S30PORTAL_VIEW_SLOT_BLUE = 1;
constexpr int S30PORTAL_VIEW_SLOT_ORANGE = 2;

void S30PortalClass_RegisterConVars(void);
// Once the engine's ClientClass list exists. Does nothing unless sdk_portal_class is 1.
void S30PortalClass_Link(void);
// One linked pair as portal_teleport needs it: the entry portal A (the one looked through)
// and the exit portal B. Origins and angles are the networked absolute values.
struct S30PortalPair_t
{
	float entryOrigin[3];
	float entryAngles[3];
	float exitOrigin[3];
	float exitAngles[3];
	float halfW;
	float halfH;
	const void* pEntry;
	const void* pExit;
};
// Active, linked pairs with both ends live. Returns the count written, at most nMax.
int S30PortalClass_GetPairs(S30PortalPair_t* pOut, int nMax);

// Script natives IsPortal and Portal_GetLinked; registered before the client VM starts.
void S30PortalClass_RegisterNatives(void);

#endif // CORE_S30_PORTAL_CLASS_S30_H
