//=============================================================================//
//
// Purpose: AutoPlayer script natives and constants on the server VM.
//
//=============================================================================//
#ifndef BOT_NATIVES_H
#define BOT_NATIVES_H

class CSquirrelVM;

void BotNatives_RegisterScriptConstants(CSquirrelVM* s);
void BotNatives_RegisterServerFunctions(CSquirrelVM* s);

#endif // BOT_NATIVES_H
