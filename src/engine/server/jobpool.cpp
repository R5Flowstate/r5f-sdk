//=============================================================================//
//
// Purpose: dedicated-server job pool size.
//
//=============================================================================//
#include "core/stdafx.h"
#include "tier0/commandline.h"
#include "jobpool.h"

#include <intrin.h>
#include <vector>

// Job system init config, built on LauncherMain's stack.
struct JobPoolConfig_t
{
	uint32_t m_nFixedThreads;  // indices below this are not workers
	uint32_t m_nReservedCores; // cores kept free of workers
	uint32_t m_nExtraReserved; // -numreservedcores
	uint32_t m_nMaxWorkers;    // -numworkerthreads
	uint32_t m_nLogicalBelow;  // physical cores <= this -> size from logical cores
};

// The engine's per-thread tables hold 28 threads, fixed ones included.
static constexpr uint32_t JOBPOOL_MAX_THREADS = 28;

static int64_t (*v_JobPool_Init)(JobPoolConfig_t* pConfig) = nullptr;
static int s_nWorkers = 0;

int JobPool_WorkerCount(void)
{
	return s_nWorkers;
}

static void JobPool_CountCores(uint32_t& nPhysical, uint32_t& nLogical)
{
	nPhysical = nLogical = 0;

	DWORD nBytes = 0;
	GetLogicalProcessorInformation(nullptr, &nBytes);
	if (!nBytes)
		return;

	std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(nBytes / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
	if (!GetLogicalProcessorInformation(info.data(), &nBytes))
		return;

	for (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION& entry : info)
	{
		if (entry.Relationship != RelationProcessorCore)
			continue;
		++nPhysical;
		nLogical += static_cast<uint32_t>(__popcnt64(entry.ProcessorMask));
	}
}

static int64_t JobPool_Init(JobPoolConfig_t* pConfig)
{
	uint32_t nPhysical, nLogical;
	JobPool_CountCores(nPhysical, nLogical);

	const char* pszWant = nullptr;
	const bool bOverride = pConfig && nLogical > 1
		&& CommandLine()->CheckParm("-sv_jobworkers", &pszWant) && pszWant;

	if (bOverride)
	{
		// "auto" leaves one logical core for the server frame thread and one for the OS.
		int nWant = (!_stricmp(pszWant, "auto")) ? static_cast<int>(nLogical) - 2 : atoi(pszWant);
		const int nCap = Min(static_cast<int>(nLogical) - 1,
			static_cast<int>(JOBPOOL_MAX_THREADS - pConfig->m_nFixedThreads));
		nWant = Clamp(nWant, 1, Max(nCap, 1));

		pConfig->m_nLogicalBelow = UINT32_MAX;
		pConfig->m_nReservedCores = 0;
		pConfig->m_nExtraReserved = 0;
		pConfig->m_nMaxWorkers = static_cast<uint32_t>(nWant);
	}

	const int64_t nThreads = v_JobPool_Init(pConfig);
	s_nWorkers = pConfig ? static_cast<int>(nThreads) - static_cast<int>(pConfig->m_nFixedThreads) : 0;

	Msg(eDLL_T::SERVER, "[JOBPOOL] %d worker thread(s) on %u physical / %u logical core(s)%s\n",
		s_nWorkers, nPhysical, nLogical, bOverride ? " (-sv_jobworkers)" : " (engine default)");
	return nThreads;
}

void VJobPool::GetAdr(void) const
{
	LogFunAdr("JobPool_Init", v_JobPool_Init);
}

void VJobPool::GetFun(void) const
{
	Module_FindPattern(g_GameDll, "48 8B C4 48 89 58 10 48 89 70 18 57 41 54 41 55 41 56 41 57 48 81 EC A0 00 00 00 "
		"0F 29 70 C8 48 8B F9 0F 29 78 B8 44 0F 29 40 A8 44 0F 29 48 98 E8").GetPtr(v_JobPool_Init);

	if (!v_JobPool_Init)
		Warning(eDLL_T::SERVER, "[JOBPOOL] job system init unresolved -- -sv_jobworkers has no effect\n");
}

void VJobPool::Detour(const bool bAttach) const
{
	if (v_JobPool_Init)
		DetourSetup(&v_JobPool_Init, &JobPool_Init, bAttach);
}
