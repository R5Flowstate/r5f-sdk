//=============================================================================//
//
// Purpose: Bot settings that a playlist can override.
//
// bot_<name> reads the playlist var ap_<name> when the playlist sets one,
// unless the convar itself was changed from its default, which always wins.
// A tunable whose setting carries a different playlist name passes it in.
//
//=============================================================================//
#ifndef BOT_TUNABLE_H
#define BOT_TUNABLE_H

class ConVar;

class BotTunable
{
public:
	explicit BotTunable(ConVar& cvar);
	BotTunable(ConVar& cvar, const char* pszPlaylistKey);

	float       GetFloat(void);
	int         GetInt(void);
	bool        GetBool(void);
	const char* GetString(void);

	// True when the value in use came from the playlist var, not the convar.
	bool        IsFromPlaylist(void);
	// True when the convar itself was changed from its default.
	bool        IsConvarChanged(void);

private:
	void Refresh(void);

	ConVar&      m_cv;
	char         m_szKey[64];
	char         m_szValue[64];
	char         m_szPlaylist[64];
	const void*  m_pRoot;
	unsigned int m_nGeneration;
	float        m_flValue;
	float        m_flNextRefresh;
	bool         m_bPlaylistHit;
	bool         m_bFromPlaylist;
};

#endif // BOT_TUNABLE_H
