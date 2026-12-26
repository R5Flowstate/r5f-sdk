//=============================================================================//
//
// Purpose: Navmesh paths and path following for server-driven bots.
//
//=============================================================================//
#ifndef BOT_NAV_H
#define BOT_NAV_H

class Vector3D;
class CPlayer;

int BotNav_FindPath(const Vector3D& start, const Vector3D& goal, Vector3D* pOut, unsigned char* pJumpOut, int nMaxOut, bool* pbReachedGoal);
bool BotNav_RandomPointAround(const Vector3D& center, float radius, Vector3D& out);
// Closest navmesh point within a few meters.
bool BotNav_SnapToMesh(const Vector3D& pos, Vector3D& out);
void BotNav_LevelShutdown(void);

// Areas paths route around (bombardments). A bot standing in one walks out.
void BotNav_AddExclusionZone(const Vector3D& center, float radius);
void BotNav_RemoveExclusionZone(const Vector3D& center, float radius);
// Point just outside the zone pos is in; false when pos is in no zone.
bool BotNav_ExclusionEscape(const Vector3D& pos, Vector3D& out);

void BotNav_Reset(int nSlot);
void BotNav_ResetAll(void);

enum BotNavPathResult_t
{
	BOTNAV_OK = 0,
	BOTNAV_PARTIAL,
	BOTNAV_WAIT,
	BOTNAV_FAIL
};

BotNavPathResult_t BotNav_RequestPath(int nSlot, const Vector3D& start, const Vector3D& goal, bool bForce);
BotNavPathResult_t BotNav_InstallPath(int nSlot, const Vector3D& start, const Vector3D& goal);
void BotNav_ClearPath(int nSlot);
bool BotNav_HasPath(int nSlot);
bool BotNav_Arrived(int nSlot);
int  BotNav_WaypointIndex(int nSlot);
int  BotNav_WaypointCount(int nSlot);
bool BotNav_GetDest(int nSlot, Vector3D& out);
// The waypoint the bot is walking to now.
bool BotNav_GetCurrentWaypoint(int nSlot, Vector3D& out);
enum BotNavSprint_t
{
	BOTNAV_SPRINT_AUTO = 0,
	BOTNAV_SPRINT_YES,
	BOTNAV_SPRINT_NO
};

void BotNav_Follow(CPlayer* pPlayer, int nSlot, BotNavSprint_t eSprint = BOTNAV_SPRINT_AUTO, bool bLook = true);
void BotNav_Log(int nSlot, const char* pszEvent);
// Seconds without progress before the unstuck inputs start; 0 = default.
void BotNav_SetUnstuckDelay(int nSlot, float flSeconds);
void BotNav_ResetProgress(int nSlot);
float BotNav_SecondsWithoutProgress(int nSlot);
void BotNav_SetCurrentWaypoint(int nSlot, const Vector3D& pos);
// Walk to pos first, then carry on to the current waypoint.
void BotNav_InsertWaypoint(int nSlot, const Vector3D& pos);

// Water. Both depth limits ship negative, which turns every rule below off.
// Depth under a spot in inches (0 when the spot is not over water).
float BotNav_WaterDepth(const Vector3D& pos);
// Intermediate nav position under more than 2 m of water (check setting on).
bool  BotNav_IsTooDeep(const Vector3D& pos);
// Every think: the 2 s depth check, the escape procedure and the swim timeout.
void  BotNav_WaterThink(CPlayer* pPlayer, int nSlot);
void  BotNav_WaterReset(int nSlot);
void  BotNav_WaterResetAll(void);

#endif // BOT_NAV_H
