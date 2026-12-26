#include "cafe_plugin.h"

static int32_t s_req;

static uint32_t lit_len(const char *s)
{
	uint32_t n;

	n = 0;
	while (s[n])
		n++;
	return n;
}

static void log_text(const char *s)
{
	cafe_log(CAFE_LOG_INFO, s, lit_len(s));
}

int32_t cafe_plugin_init(void)
{
	static const char accept_name[] = "Accept";
	static const char accept_value[] = "application/json";
	static const char url[] = "https://api.example.com/v1/status?q=1%20ok";
	int32_t rc;

	rc = cafe_http_header(accept_name, lit_len(accept_name), accept_value, lit_len(accept_value));
	if (rc != CAFE_OK)
		return rc;
	s_req = cafe_http_request(0, url, lit_len(url), 0, 0);
	if (s_req < 0)
		return s_req;
	log_text("httpdemo requested");
	return CAFE_OK;
}

int32_t cafe_plugin_shutdown(void)
{
	return CAFE_OK;
}

int32_t cafe_on_http(int32_t id, int32_t status, int32_t bodyLen)
{
	char body[256];
	int32_t n;

	(void)id;
	if (status <= 0 || bodyLen <= 0)
		return CAFE_OK;
	n = cafe_http_read(body, (uint32_t)sizeof(body));
	if (n > 0)
	{
		body[n < (int32_t)sizeof(body) ? n : (int32_t)sizeof(body) - 1] = 0;
		log_text(body);
	}
	return CAFE_OK;
}

int32_t cafe_on_level_init(void)
{
	return CAFE_OK;
}

int32_t cafe_on_level_shutdown(void)
{
	return CAFE_OK;
}

int32_t cafe_on_frame(void)
{
	return CAFE_OK;
}

int32_t cafe_on_client_connect(int32_t slot)
{
	(void)slot;
	return 1;
}

int32_t cafe_on_client_disconnect(int32_t slot)
{
	(void)slot;
	return CAFE_OK;
}

int32_t cafe_on_chat(int32_t slot, int32_t teamOnly)
{
	(void)slot;
	(void)teamOnly;
	return 1;
}

int32_t cafe_on_usercmd(int32_t slot)
{
	(void)slot;
	return CAFE_OK;
}

int32_t cafe_on_net(int32_t slot)
{
	(void)slot;
	return CAFE_OK;
}

int32_t cafe_on_native(int32_t vm, int32_t fnId)
{
	(void)vm;
	(void)fnId;
	return CAFE_OK;
}

int32_t cafe_on_command(int32_t cmdId)
{
	(void)cmdId;
	return CAFE_OK;
}

int32_t cafe_on_timer(int32_t id)
{
	(void)id;
	return CAFE_OK;
}

CAFE_NATIVE_ENTRY()
