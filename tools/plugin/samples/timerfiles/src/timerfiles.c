#include "cafe_plugin.h"

static const char s_path[] = "state/counter.txt";
static int32_t s_timer;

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

static void log_tick(uint32_t tick)
{
	char buf[48];
	const char *prefix;
	uint32_t i;
	uint32_t p;
	char digits[12];
	uint32_t d;

	prefix = "tick ";
	i = 0;
	p = 0;
	while (prefix[p] && i + 1 < (uint32_t)sizeof(buf))
	{
		buf[i] = prefix[p];
		i++;
		p++;
	}
	d = 0;
	do
	{
		digits[d++] = (char)('0' + (tick % 10));
		tick /= 10;
	} while (tick != 0 && d < sizeof(digits));
	while (d > 0 && i + 1 < (uint32_t)sizeof(buf))
		buf[i++] = digits[--d];
	cafe_log(CAFE_LOG_INFO, buf, i);
}

static uint32_t parse_count(const char *buf, int32_t n)
{
	uint32_t v;
	int32_t i;

	v = 0;
	for (i = 0; i < n; i++)
	{
		if (buf[i] < '0' || buf[i] > '9')
			break;
		v = v * 10 + (uint32_t)(buf[i] - '0');
		if (v > 100000000u)
			return 0;
	}
	return v;
}

static uint32_t format_count(char *buf, uint32_t v)
{
	char digits[12];
	uint32_t d;
	uint32_t i;

	d = 0;
	do
	{
		digits[d++] = (char)('0' + (v % 10));
		v /= 10;
	} while (v != 0 && d < sizeof(digits));
	i = 0;
	while (d > 0)
		buf[i++] = digits[--d];
	return i;
}

int32_t cafe_plugin_init(void)
{
	uint32_t plen;

	plen = lit_len(s_path);
	s_timer = -1;
	if (cafe_file_write(s_path, plen, "", 0) < 0)
	{
		/* not fatal: the first tick still writes the counter */
	}
	s_timer = cafe_timer_set(1000, 1);
	if (s_timer < 0)
		return s_timer;
	log_text("timerfiles loaded");
	return CAFE_OK;
}

int32_t cafe_plugin_shutdown(void)
{
	if (s_timer > 0)
		cafe_timer_cancel(s_timer);
	s_timer = -1;
	return CAFE_OK;
}

int32_t cafe_on_timer(int32_t id)
{
	char buf[32];
	int32_t n;
	uint32_t count;
	uint32_t len;
	uint32_t plen;

	if (id != s_timer)
		return CAFE_OK;
	plen = lit_len(s_path);
	n = cafe_file_read(s_path, plen, buf, (uint32_t)sizeof(buf));
	count = 0;
	if (n > 0)
		count = parse_count(buf, n);
	count++;
	len = format_count(buf, count);
	if (cafe_file_write(s_path, plen, buf, len) < 0)
	{
		log_text("write failed");
		return CAFE_ERR;
	}
	log_tick(count);
	return CAFE_OK;
}

int32_t cafe_on_http(int32_t id, int32_t status, int32_t bodyLen)
{
	(void)id;
	(void)status;
	(void)bodyLen;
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

CAFE_NATIVE_ENTRY()
