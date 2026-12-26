//=====================================================================================//
//
// Purpose
//
//=====================================================================================//

#include <core/stdafx.h>
#include <tier1/strtools.h>
#include <localize/localize.h>
#include <engine/common.h>

/*
==============================
COM_FormatSeconds

==============================
*/
const char* COM_FormatSeconds(int seconds)
{
	static char string[64];

	int hours = 0;
	int minutes = seconds / 60;

	if (minutes > 0)
	{
		seconds -= (minutes * 60);
		hours = minutes / 60;

		if (hours > 0)
		{
			minutes -= (hours * 60);
		}
	}

	if (hours > 0)
	{
		Q_snprintf(string, sizeof(string), "%2i:%02i:%02i", hours, minutes, seconds);
	}
	else
	{
		Q_snprintf(string, sizeof(string), "%02i:%02i", minutes, seconds);
	}

	return string;
}

#ifdef DEDICATED
static char s_szHostShutdownReason[256];
static double s_flHostShutdownReasonTime = 0.0;

// A script error explains itself as a banner, a rule, then file, line and error.
static void COM_NoteHostShutdownReason(const char* pszText)
{
	const char* const pszRule = strstr(pszText, "------");
	const char* pszFrom = pszRule ? pszRule + strspn(pszRule, "-") : pszText;
	while (*pszFrom && static_cast<unsigned char>(*pszFrom) <= 32)
		pszFrom++;

	size_t n = static_cast<size_t>(V_snprintf(s_szHostShutdownReason, sizeof(s_szHostShutdownReason), "%s",
		pszRule ? "Script error: " : ""));
	for (; *pszFrom && n + 1 < sizeof(s_szHostShutdownReason); pszFrom++)
	{
		const unsigned char c = static_cast<unsigned char>(*pszFrom);
		if (c < 32 && n && s_szHostShutdownReason[n - 1] == ' ')
			continue;
		s_szHostShutdownReason[n++] = c < 32 ? ' ' : static_cast<char>(c);
	}
	s_szHostShutdownReason[n] = '\0';
	s_flHostShutdownReasonTime = Plat_FloatTime();
}

bool COM_TakeHostShutdownReason(char* pszOut, size_t nOut)
{
	const bool bFresh = s_szHostShutdownReason[0] && Plat_FloatTime() - s_flHostShutdownReasonTime < 5.0;
	if (bFresh)
		V_snprintf(pszOut, nOut, "%s", s_szHostShutdownReason);
	s_szHostShutdownReason[0] = '\0';
	return bFresh;
}
#endif // DEDICATED

/*
==============================
COM_ExplainDisconnection

==============================
*/
void COM_ExplainDisconnection(bool bPrint, const char* fmt, ...)
{
	char szBuf[1024];
	{/////////////////////////////
		va_list vArgs;
		va_start(vArgs, fmt);

		const int ret = V_vsnprintf(szBuf, sizeof(szBuf), fmt, vArgs);

		if (ret < 0)
			szBuf[0] = '\0';

		va_end(vArgs);
	}/////////////////////////////

	// Strip trailing control characters (CR/LF etc.) so UI won't render squares
	{
		size_t n = strlen(szBuf);
		while (n > 0)
		{
			unsigned char c = (unsigned char)szBuf[n - 1];
			if (c >= 32 && c != 0x7F) break;
			szBuf[--n] = '\0';
		}
	}

#ifdef DEDICATED
	COM_NoteHostShutdownReason(szBuf);
#endif // DEDICATED

	if (bPrint)
	{
		if (szBuf[0] == '#' && g_ppVGuiLocalize && *g_ppVGuiLocalize)
		{
			wchar_t formatStr[1024];
			const wchar_t* wpchReason = (*g_ppVGuiLocalize)->Find(szBuf);
			if (wpchReason)
			{
				wcsncpy(formatStr, wpchReason, sizeof(formatStr) / sizeof(wchar_t));

				char conStr[256];
				(*g_ppVGuiLocalize)->ConvertUnicodeToANSI(formatStr, conStr, sizeof(conStr));
				Error(eDLL_T::CLIENT, NO_ERROR, "%s\n", conStr);
			}
			else
				Error(eDLL_T::CLIENT, NO_ERROR, "%s\n", szBuf);
		}
		else
		{
			Error(eDLL_T::CLIENT, NO_ERROR, "%s\n", szBuf);
		}
	}

	v_COM_ExplainDisconnection(bPrint, "%s", szBuf);
}

#ifndef CLIENT_DLL
void VCommon::Detour(const bool bAttach) const
{
	DetourSetup(&v_COM_ExplainDisconnection, COM_ExplainDisconnection, bAttach);
	if (v_COM_Notify)
	{
		DetourSetup(&v_COM_Notify, H_COM_Notify, bAttach);
	}
}
#endif // !CLIENT_DLL

__int64 __fastcall H_COM_Notify(void* a1, unsigned int a2, __int64 a3, const char* fmt, ...)
{
    if (!v_COM_Notify) return 0; // safety

    char buffer[1024]; buffer[0] = '\0';
    va_list va; va_start(va, fmt);
    _vsnprintf_s(buffer, _countof(buffer), _TRUNCATE, fmt, va);
    va_end(va);

    // strip trailing control chars
    size_t n = strlen(buffer);
    while (n > 0)
    {
        unsigned char c = (unsigned char)buffer[n - 1];
        if (c >= 32 && c != 0x7F) break;
        buffer[--n] = '\0';
    }

    if (v_COM_NotifySink)
    {
        return v_COM_NotifySink(a2, a3, "%c%s", 75, buffer);
    }
    // Fallback: call original to preserve behavior
    return v_COM_Notify(a1, a2, a3, "%s", buffer);
}
