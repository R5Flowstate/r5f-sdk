#pragma once

#include <string>
#include <vector>

class CPlayer;
class CClient;

bool FlowstateChat_VerbDenied(const char* pszVerb);

bool FlowstateChat_RegisterCommand(const char* pszName, const char* pszHelp);
int FlowstateChat_CommandCount();
bool FlowstateChat_HasMessageHook();
bool FlowstateChat_HasAny();
void FlowstateChat_SetMessageHook(bool bEnabled);
void FlowstateChat_SetResult(bool bBlocked, const char* pszText, size_t nLen);
std::vector<std::string> FlowstateChat_StagedArgs();
void FlowstateChat_ResetVm();

bool FlowstateChat_FloodAllows(int nSlot, CPlayer* pPlayer);
bool FlowstateChat_TryRunScriptCommand(CPlayer* pPlayer, CClient* pClient, const char* pszText);
bool FlowstateChat_OnChatMessage(CPlayer* pPlayer, const char* pszText, bool bIsTeam,
	std::string& outText, bool& bOutDrop);

bool FlowstateChat_PrintToPlayer(CPlayer* pPlayer, const char* pszText, int r, int g, int b);
void FlowstateChat_Broadcast(const char* pszText, int r, int g, int b);
bool FlowstateChat_ClientPrint(CPlayer* pPlayer, const char* pszText);
bool FlowstateChat_PlayerCanReceiveUi(CPlayer* pPlayer);
bool FlowstateChat_UiRateTake(CPlayer* pPlayer);
int FlowstateChat_NextPollId();

// gameinterface.cpp
void Chat_DeliverPlayerMessage(const CPlayer* pSenderPlayer, const char* pszText, bool bIsTeamChat);
bool FlowstateChat_SendAs(CPlayer* pSender, const char* pszText, bool bIsTeam);
