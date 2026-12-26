#include "cafe_plugin.hpp"

static cafe::ConVar s_enabled;
static int32_t s_sent;

static int32_t OnInit()
{
	s_enabled = cafe::ConVar::Register("enabled", "1", "Forward damage events to the server script.", CAFE_CVAR_ARCHIVE);
	s_sent = 0;
	cafe::Log("eventdemo_cpp loaded");
	return CAFE_OK;
}

static int32_t OnShutdown()
{
	return CAFE_OK;
}

static int32_t OnDamage(uint32_t victimEnt, uint32_t attackerEnt, int32_t damageMilli)
{
	static const char s_cb[] = "PluginCallback_eventdemo_cpp_OnDamage";
	if (s_sent >= 8 || !s_enabled.Valid() || !s_enabled.GetInt())
		return CAFE_OK;
	const cafe::Ent victim(victimEnt);
	const cafe::Ent attacker(attackerEnt);
	if (!victim.Valid())
		return CAFE_OK;
	cafe::LogFmt(CAFE_LOG_INFO, "damage %d ent %d hp %d", damageMilli, (unsigned int)victimEnt, victim.Health());
	if (cafe_script_push_ent(victim.Handle()) != CAFE_OK)
		return CAFE_OK;
	if (cafe_script_push_ent(attacker.Handle()) != CAFE_OK)
		return CAFE_OK;
	if (cafe_script_push_int(damageMilli) != CAFE_OK)
		return CAFE_OK;
	if (cafe_script_call(CAFE_VM_SERVER, s_cb, (uint32_t)(sizeof(s_cb) - 1)) == CAFE_OK)
		s_sent++;
	return CAFE_OK;
}

CAFE_PLUGIN_HPP_CALLBACKS({
	OnInit, OnShutdown, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, OnDamage, 0
})

extern "C"
{
	CAFE_NATIVE_ENTRY()
}
