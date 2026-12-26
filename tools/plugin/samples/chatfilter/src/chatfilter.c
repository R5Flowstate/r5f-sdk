#include "cafe_plugin.h"

#define WORD_CAP 128
#define WORD_MAX 31
#define STORE_CAP 4096
#define MSG_CAP 4096

static char s_words[WORD_CAP][WORD_MAX + 1];
static int32_t s_wordCount;
static int32_t s_enabled;

static int32_t lower_ascii(int32_t c)
{
	if (c >= 'A' && c <= 'Z')
		return c + ('a' - 'A');
	return c;
}

static uint32_t lit_len(const char *s)
{
	uint32_t n;

	n = 0;
	while (s[n])
		n++;
	return n;
}

static int word_eq(const char *a, const char *b, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
	{
		if (a[i] != b[i])
			return 0;
	}
	return a[n] == 0;
}

static uint32_t word_len(const char *w)
{
	uint32_t n;

	n = 0;
	while (n < WORD_MAX && w[n])
		n++;
	return n;
}

static int contains_ci(const char *hay, uint32_t hayLen, const char *needle, uint32_t needleLen)
{
	uint32_t i;
	uint32_t j;

	if (needleLen == 0 || needleLen > hayLen)
		return 0;
	for (i = 0; i + needleLen <= hayLen; i++)
	{
		for (j = 0; j < needleLen; j++)
		{
			if (lower_ascii((unsigned char)hay[i + j]) != lower_ascii((unsigned char)needle[j]))
				break;
		}
		if (j == needleLen)
			return 1;
	}
	return 0;
}

static int save_words(void)
{
	char buf[STORE_CAP];
	int32_t used;
	int32_t i;
	uint32_t j;
	uint32_t n;

	used = 0;
	for (i = 0; i < s_wordCount; i++)
	{
		n = word_len(s_words[i]);
		if (used != 0)
		{
			if (used + 1 >= STORE_CAP)
				return 0;
			buf[used++] = '\n';
		}
		if (used + (int32_t)n >= STORE_CAP)
			return 0;
		for (j = 0; j < n; j++)
			buf[used++] = s_words[i][j];
	}
	if (cafe_storage_set("words", 5, buf, (uint32_t)used) < 0)
		return 0;
	return 1;
}

static int add_word(const char *s, uint32_t n, int persist)
{
	char norm[WORD_MAX + 1];
	uint32_t i;
	int32_t saved;

	if (n == 0 || n > WORD_MAX)
		return 0;
	for (i = 0; i < n; i++)
	{
		unsigned char c;

		c = (unsigned char)s[i];
		if (c >= 'A' && c <= 'Z')
			c = (unsigned char)(c - 'A' + 'a');
		if (c < 0x21 || c > 0x7e)
			return 0;
		norm[i] = (char)c;
	}
	norm[n] = 0;
	for (i = 0; i < (uint32_t)s_wordCount; i++)
	{
		if (word_eq(s_words[i], norm, n))
			return 1;
	}
	if (s_wordCount >= WORD_CAP)
		return 0;
	for (i = 0; i < n; i++)
		s_words[s_wordCount][i] = norm[i];
	s_words[s_wordCount][n] = 0;
	s_wordCount++;
	if (!persist)
		return 1;
	saved = save_words();
	if (!saved)
	{
		s_wordCount--;
		s_words[s_wordCount][0] = 0;
		return 0;
	}
	return 1;
}

static void load_words(void)
{
	char buf[STORE_CAP];
	int32_t n;
	int32_t i;
	int32_t start;

	s_wordCount = 0;
	n = cafe_storage_get("words", 5, buf, (uint32_t)sizeof(buf));
	if (n <= 0)
		return;
	if (n > (int32_t)sizeof(buf))
		n = (int32_t)sizeof(buf);
	start = 0;
	for (i = 0; i <= n; i++)
	{
		if (i == n || buf[i] == '\n' || buf[i] == '\r')
		{
			if (i > start)
				add_word(buf + start, (uint32_t)(i - start), 0);
			start = i + 1;
		}
	}
}

static void log_blocked(const char *word, uint32_t n)
{
	char buf[80];
	const char *prefix;
	uint32_t i;
	uint32_t p;

	prefix = "chat blocked: ";
	i = 0;
	p = 0;
	while (prefix[p] && i + 1 < (uint32_t)sizeof(buf))
	{
		buf[i] = prefix[p];
		i++;
		p++;
	}
	p = 0;
	while (p < n && i + 1 < (uint32_t)sizeof(buf))
	{
		buf[i] = word[p];
		i++;
		p++;
	}
	cafe_log(CAFE_LOG_INFO, buf, i);
}

int32_t cafe_plugin_init(void)
{
	uint8_t argTypes[1];
	int32_t rc;
	const char *helpCvar;
	const char *helpCmd;

	s_wordCount = 0;
	s_enabled = 0;
	helpCvar = "block chat that contains a listed word";
	s_enabled = cafe_convar_register("enabled", 7, "1", 1, helpCvar, lit_len(helpCvar), 0);
	if (s_enabled < 0)
		return s_enabled;
	helpCmd = "add a word to the chat filter";
	rc = cafe_concommand_register("add", 3, helpCmd, lit_len(helpCmd), 1);
	if (rc < 0)
		return rc;
	argTypes[0] = (uint8_t)CAFE_T_STRING;
	rc = cafe_script_register(CAFE_VM_SERVER, "AddWord", 7, argTypes, 1, CAFE_T_BOOL, 1);
	if (rc < 0)
		return rc;
	load_words();
	return CAFE_OK;
}

int32_t cafe_plugin_shutdown(void)
{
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
	char msg[MSG_CAP];
	int32_t n;
	int32_t i;
	uint32_t wlen;

	(void)slot;
	(void)teamOnly;
	if (cafe_convar_get_int(s_enabled) == 0)
		return 1;
	n = cafe_chat_text(msg, (uint32_t)sizeof(msg));
	if (n < 0)
		return 1;
	if (n > (int32_t)sizeof(msg))
		n = (int32_t)sizeof(msg);
	for (i = 0; i < s_wordCount; i++)
	{
		wlen = word_len(s_words[i]);
		if (wlen && contains_ci(msg, (uint32_t)n, s_words[i], wlen))
		{
			log_blocked(s_words[i], wlen);
			return 0;
		}
	}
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
	char word[WORD_MAX + 1];
	int32_t n;

	if (fnId != 1)
		return CAFE_OK;
	if (vm != CAFE_VM_SERVER)
	{
		cafe_ret_bool(0);
		return CAFE_DENIED;
	}
	if (cafe_arg_count() < 1)
	{
		cafe_ret_bool(0);
		return CAFE_BADARG;
	}
	n = cafe_arg_string(0, word, (uint32_t)sizeof(word));
	if (n <= 0 || n > WORD_MAX)
	{
		cafe_ret_bool(0);
		return CAFE_OK;
	}
	cafe_ret_bool(add_word(word, (uint32_t)n, 1) ? 1 : 0);
	return CAFE_OK;
}

int32_t cafe_on_command(int32_t cmdId)
{
	char word[WORD_MAX + 1];
	int32_t n;

	if (cmdId != 1)
		return CAFE_OK;
	if (cafe_cmd_argc() < 2)
		return CAFE_BADARG;
	n = cafe_cmd_arg(1, word, (uint32_t)sizeof(word));
	if (n <= 0 || n > WORD_MAX)
		return CAFE_BADARG;
	if (!add_word(word, (uint32_t)n, 1))
		return CAFE_ERR;
	return CAFE_OK;
}

int32_t cafe_on_timer(int32_t id)
{
	(void)id;
	return CAFE_OK;
}

int32_t cafe_on_http(int32_t id, int32_t status, int32_t bodyLen)
{
	(void)id;
	(void)status;
	(void)bodyLen;
	return CAFE_OK;
}

CAFE_NATIVE_ENTRY()
