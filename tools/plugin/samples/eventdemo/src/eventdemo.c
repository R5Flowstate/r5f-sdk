#include "cafe_plugin.h"

static int32_t s_sent;

static void log_text(const char *s)
{
	uint32_t n;

	n = 0;
	while (s[n])
		n++;
	cafe_log(CAFE_LOG_INFO, s, n);
}

int32_t cafe_plugin_init(void)
{
	s_sent = 0;
	log_text("eventdemo loaded");
	return CAFE_OK;
}

int32_t cafe_plugin_shutdown(void)
{
	return CAFE_OK;
}

int32_t cafe_on_damage(uint32_t victimEnt, uint32_t attackerEnt, int32_t damageMilli)
{
	static const char name[] = "PluginCallback_eventdemo_OnDamage";

	if (s_sent >= 8)
		return CAFE_OK;
	if (cafe_script_push_ent(victimEnt) != CAFE_OK)
		return CAFE_OK;
	if (cafe_script_push_ent(attackerEnt) != CAFE_OK)
		return CAFE_OK;
	if (cafe_script_push_int(damageMilli) != CAFE_OK)
		return CAFE_OK;
	if (cafe_script_call(CAFE_VM_SERVER, name, (uint32_t)(sizeof(name) - 1)) == CAFE_OK)
		s_sent++;
	return CAFE_OK;
}

CAFE_NATIVE_ENTRY()
