#include "flowstate_engine.hpp"

extern "C" __declspec(dllexport) bool FlowstateEngine_Init(const FlowstateEngineApi* api, FlowstateEngineMod* self)
{
	if (!api || !self || api->version < 1 || self->size < sizeof(FlowstateEngineMod))
		return false;
	if (!api->convars || !api->convars->register_convar)
		return false;
	const int32_t rc = fse::RegisterConVar(self, api, "example", "0", "Engine mod example convar.", FLOWSTATE_ENGINE_CVAR_ARCHIVE);
	return rc == FLOWSTATE_ENGINE_OK;
}
