#ifndef SNDC_S30_REMAP_H
#define SNDC_S30_REMAP_H
//=============================================================================//
//
// Purpose: script netvars for the S30.1 client (+bridge_client_set s30).
//
// Both sides give each netvar the next slot of its (category, internal type) in
// their own registration order, and the S30 client registers a different set per
// playlist and map. The dedi sends its arrays in its own slots (in the S30 client's
// counts, so they bind) and each client its netvar table by name, from which the
// client renumbers its own registrations.
//
//=============================================================================//

class CClient;

// S2C frame (untyped net_ScriptMessage): [u32 'NVD1'][u32 registration id][u16 total]
// [u16 first][u8 n] then n x [u8 dedi category][u8 dedi type][u8 slot][u8 second slot]
// [u8 len][name].
constexpr uint32_t BRIDGE_S2C_NETVARTABLE_MAGIC = 0x3144564Eu; // 'NVD1'

// SendTable init (dt_extend, before the S21 wrapper deep-clone): S30 counts, m_times
// renamed m_float32s. Returns the arrays reshaped.
int SNDCS30_ReshapeSendTables(void** ppTables, int nTables, bool bFinal);

// A client connected: it gets the netvar table at once, ahead of its server info.
void SNDCS30_OnClientConnect(CClient* pClient);

// Server frame: sends the table again to clients that have an older level's.
void SNDCS30_Frame(void);

#endif // SNDC_S30_REMAP_H
