#ifndef CORE_S30_PSO_DIAG_H
#define CORE_S30_PSO_DIAG_H
//=============================================================================//
//
// Purpose: reports every failed ID3D12Device::CreateGraphicsPipelineState.
//
//=============================================================================//

void S30PsoDiag_EnableDebugLayerIfAsked(void);
bool S30PsoDiag_Install(void);
// GetTickCount64 of the last graphics pipeline create, 0 before the first.
unsigned long long S30PsoDiag_LastCreateMs(void);

#endif // CORE_S30_PSO_DIAG_H
