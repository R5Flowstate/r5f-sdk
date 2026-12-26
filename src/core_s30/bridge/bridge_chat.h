#ifndef CORE_S30_BRIDGE_CHAT_H
#define CORE_S30_BRIDGE_CHAT_H
//=============================================================================//
//
// Purpose: S30 client chat hook queue and callback bridge (CLIENT VM).
//
//=============================================================================//
#include <stdint.h>
#include <stddef.h>
#include "pluginsystem/chat_ui_api.h"

void S30Chat_OnDisconnect(void);
void S30Chat_OnVmStart(void);
void S30Chat_FrameTick(void);

bool S30Chat_HasHook(void);
void S30Chat_SetHook(bool bEnabled);
void S30Chat_SetClientResult(bool bBlocked, const char* pszText, size_t nLen);

bool S30Chat_QueueSystemSayText(const char* pszPrefix, const char* pszMessage, bool bAdmin);
bool S30Chat_QueueChatBuilder(const ChatUiChatBuilderMsg& msg);
bool S30Chat_QueueSayText(const ChatUiSayTextMsg& msg, const uint8_t* pPayload, int nBytes);

void S30Chat_ChatWrite(const char* pszText, uint8_t r, uint8_t g, uint8_t b);

#endif // CORE_S30_BRIDGE_CHAT_H
