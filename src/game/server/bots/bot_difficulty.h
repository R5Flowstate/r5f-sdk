//=============================================================================//
//
// Purpose: The difficulty scalar autoplayers scale from, and every system that
// moves it: the named difficulty profiles, the behaviour-profile document, the
// scaling controller, the alive-count ramp and AFK takeover.
//
//=============================================================================//
#ifndef BOT_DIFFICULTY_H
#define BOT_DIFFICULTY_H

// A behaviour setting a difficulty profile can write. A profile that does not
// name a key leaves the value the key already has.
enum BotProfileKey_t
{
	BOTPROFILE_RAW_DIFFICULTY = 0,
	BOTPROFILE_STRAFE_PRESS_MIN,
	BOTPROFILE_STRAFE_PRESS_MAX,
	BOTPROFILE_CROUCH_PROBABILITY,
	BOTPROFILE_CROUCH_DURATION,
	BOTPROFILE_SUPPRESSIVE_FIRE,
	BOTPROFILE_HUMAN_PITY_TIMER,
	BOTPROFILE_SUPPRESSIVE_THRESHOLD,
	BOTPROFILE_SUPPRESSIVE_TIMEOUT,
	BOTPROFILE_USE_DYNAMIC,
	BOTPROFILE_COUNT
};

void BotDifficulty_Init(void);
void BotDifficulty_Shutdown(void);
// Once per server frame; cheap with every controller off.
void BotDifficulty_Think(void);

float BotDifficulty_GetRaw(void);
void  BotDifficulty_SetRaw(float flValue);
float BotDifficulty_GetMin(void);
float BotDifficulty_GetMax(void);
bool  BotDifficulty_GetGranular(void);
bool  BotDifficulty_GetSpread(void);
bool  BotDifficulty_GetGameplayMode(void);
bool  BotDifficulty_GetUseDynamic(void);

// Per-autoplayer difficulty: the scalar while granular is off, the bot's own
// value while it is on, -1 when the slot holds no autoplayer.
float BotDifficulty_GetAgent(int nSlot);
// Sets one bot's difficulty and switches the other controllers off, so they
// cannot fight the value. False when the slot holds no autoplayer.
bool  BotDifficulty_SetAgent(int nSlot, float flValue);
// Same for every autoplayer on a team.
void  BotDifficulty_SetSquad(int nTeam, float flValue);
int   BotDifficulty_GetAgentCount(void);
int   BotDifficulty_GetAliveCount(void);

int         BotDifficulty_ProfileCount(void);
const char* BotDifficulty_ProfileName(int nIndex);
float       BotDifficulty_ProfileThreshold(int nIndex);
int         BotDifficulty_FindProfile(const char* pszName);
// Index of the profile whose band this difficulty falls in; -1 when there is
// no profile.
int         BotDifficulty_BandIndex(float flSkill);
const char* BotDifficulty_ProfileNameForSkill(float flSkill);
// The built-in value of this key at this difficulty. False when the band does
// not carry the key.
bool        BotDifficulty_BandValue(float flSkill, BotProfileKey_t eKey, float& flOut);
// One-shot write of the profile's named keys into the live settings.
bool        BotDifficulty_ApplyProfile(int nIndex);
bool        BotDifficulty_ApplyProfileByName(const char* pszName);
const char* BotDifficulty_CurrentProfileName(void);
bool        BotDifficulty_GetProfileKeyValue(const char* pszName, BotProfileKey_t eKey, float& flOut);
// Setting name the document spells for a key, and whether it is a whole number.
const char* BotDifficulty_KeyName(int nKey);
bool        BotDifficulty_KeyIsWhole(int nKey);

bool        BotDifficulty_SetProfileDocument(const char* pszText, int nLen, bool bIsMMR);
bool        BotDifficulty_ReloadProfiles(void);
void        BotDifficulty_SelectByMMR(float flAverageMMR);
bool        BotDifficulty_SelectByIndex(int nSelection);
const char* BotDifficulty_CurrentMMRProfileName(void);

// Seconds of client inactivity before the AI takes the slot over; negative is
// off, and anything under half a second takes over at once.
bool  BotDifficulty_ShouldTakeoverAFK(float flInactivity);
float BotDifficulty_GetAFKTakeover(void);

// Scaling feedback: the sample the controller runs on.
void BotDifficulty_NotifyKill(int nSlot);
void BotDifficulty_NotifyHurt(int nSlot);
void BotDifficulty_NotifyAction(void);
// Alive-count ramp: one call per autoplayer coming and going.
void BotDifficulty_NotifySpawned(void);
void BotDifficulty_NotifyDespawned(void);

#endif // BOT_DIFFICULTY_H
