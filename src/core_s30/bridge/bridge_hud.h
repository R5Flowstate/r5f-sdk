#ifndef CORE_S30_BRIDGE_HUD_H
#define CORE_S30_BRIDGE_HUD_H
//=============================================================================//
//
// Purpose: the dedi SDK's chat lanes (svc_SystemSayText 67, svc_ChatBuilder 70)
// and svc_PlaylistChange (32) on the S30 client. Engine thread.
//
//=============================================================================//
#include <cstdint>
#include <string>
#include <vector>
#include "pluginsystem/chat_ui_api.h"

struct S30BitReader_t;

void S30Hud_Install(void);
void S30Hud_RegisterConVars(void);
// hud_setting_chat below 2 (player chat shown).
bool S30Hud_AllowsPlayerChat(void);
bool S30Hud_ServerMessageAllowed(bool bAdmin);
bool S30Hud_AllowsChatMessage(bool bAdmin, bool bPlayerChat, int nSlot);
void S30Hud_PrintLine(const char* pszRaw, const char* pszPrefix);
// One chat line drawn piece by piece, each in its own colour.
void S30Hud_PrintRuns(const std::vector<ChatUiRun>& runs);
void S30Hud_PrintChatBuilder(const ChatUiChatBuilderMsg& msg);
// "name: text" with the name coloured for the local player, a teammate or an enemy.
void S30Hud_PrintPlayerChat(int nSenderSlot, bool bTeamChat, const std::string& name, const std::string& text);
void S30Hud_SystemSayText(const char* pszPrefix, const char* pszMessage, bool bAdmin);
// The 70 payload after its 16-bit length.
void S30Hud_ChatBuilder(const uint8_t* pPayload, int nBytes);
void S30Hud_PlaylistChange(const char* pszName);

// S3 svc_PlaylistOverrides (34): decode into the override table read by the
// playlist var reader. False stops the packet (no re-align target).
bool S30PlaylistOverrides_OnS3Message(S30BitReader_t& r);
// Drop the table (disconnect / new session).
void S30PlaylistOverrides_Reset(void);
// Server value for pszVar when the table holds an allowed override, else null.
const char* S30PlaylistOverrides_Find(const char* pszVar);

#endif // CORE_S30_BRIDGE_HUD_H
