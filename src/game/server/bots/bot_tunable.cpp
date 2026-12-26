//=============================================================================//
//
// Purpose: Bot settings that a playlist can override.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier1/cvar.h"
#include "mathlib/mathlib.h"
#include "common/protocol.h"
#include "game/server/player.h"
#include "rtech/playlists/playlists.h"
#include "bot_tunable.h"

static constexpr float BOTTUNABLE_REFRESH = 1.0f;

BotTunable::BotTunable(ConVar& cvar)
	: BotTunable(cvar, nullptr)
{
}

BotTunable::BotTunable(ConVar& cvar, const char* const pszPlaylistKey)
	: m_cv(cvar), m_pRoot(nullptr), m_nGeneration(0), m_flValue(0.0f), m_flNextRefresh(0.0f),
	m_bPlaylistHit(false), m_bFromPlaylist(false)
{
	m_szKey[0] = '\0';
	m_szValue[0] = '\0';
	m_szPlaylist[0] = '\0';
	if (pszPlaylistKey && pszPlaylistKey[0])
		V_strncpy(m_szKey, pszPlaylistKey, sizeof(m_szKey));
}

void BotTunable::Refresh(void)
{
	const float flNow = gpGlobals ? gpGlobals->curTime : 0.0f;
	// A level change resets the clock, so a time in the past also refreshes.
	if (m_flNextRefresh > 0.0f && flNow < m_flNextRefresh && flNow + BOTTUNABLE_REFRESH * 2.0f > m_flNextRefresh)
		return;
	m_flNextRefresh = flNow + BOTTUNABLE_REFRESH;

	if (!m_szKey[0])
	{
		const char* pszName = m_cv.GetName();
		if (V_strncmp(pszName, "bot_", 4) == 0)
			pszName += 4;
		V_snprintf(m_szKey, sizeof(m_szKey), "ap_%s", pszName);
	}

	m_bFromPlaylist = false;
	const char* const pszDefault = m_cv.GetDefault();
	if (pszDefault && V_strcmp(m_cv.GetString(), pszDefault) != 0)
		return;

	// The playlist lookup walks the whole playlist file, so it only runs again
	// when the file or the current playlist changed.
	const char* const pszPlaylist = Playlists_GetCurrentName();
	const void* const pRoot = Playlists_GetRootKV();
	const unsigned int nGeneration = Playlists_GetGeneration();
	if (nGeneration == m_nGeneration && pRoot == m_pRoot && V_strcmp(pszPlaylist, m_szPlaylist) == 0)
	{
		m_bFromPlaylist = m_bPlaylistHit;
		return;
	}
	m_nGeneration = nGeneration;
	m_pRoot = pRoot;
	V_strncpy(m_szPlaylist, pszPlaylist, sizeof(m_szPlaylist));
	m_bPlaylistHit = false;

	const char* const pszVar = Playlists_FindVar(pszPlaylist, m_szKey);
	if (!pszVar || !pszVar[0])
		return;

	V_strncpy(m_szValue, pszVar, sizeof(m_szValue));
	float flValue = static_cast<float>(atof(m_szValue));
	if (!IsFinite(flValue))
		return;
	float flBound;
	if (m_cv.GetMin(flBound))
		flValue = Max(flValue, flBound);
	if (m_cv.GetMax(flBound))
		flValue = Min(flValue, flBound);
	m_flValue = flValue;
	m_bPlaylistHit = true;
	m_bFromPlaylist = true;
}

float BotTunable::GetFloat(void)
{
	Refresh();
	return m_bFromPlaylist ? m_flValue : m_cv.GetFloat();
}

int BotTunable::GetInt(void)
{
	Refresh();
	return m_bFromPlaylist ? static_cast<int>(m_flValue) : m_cv.GetInt();
}

bool BotTunable::GetBool(void)
{
	Refresh();
	return m_bFromPlaylist ? m_flValue != 0.0f : m_cv.GetBool();
}

const char* BotTunable::GetString(void)
{
	Refresh();
	return m_bFromPlaylist ? m_szValue : m_cv.GetString();
}

bool BotTunable::IsFromPlaylist(void)
{
	Refresh();
	return m_bFromPlaylist;
}

bool BotTunable::IsConvarChanged(void)
{
	Refresh();
	const char* const pszDefault = m_cv.GetDefault();
	return pszDefault && V_strcmp(m_cv.GetString(), pszDefault) != 0;
}
