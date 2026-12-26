//=============================================================================//
//
// Purpose: Header-only C++17 wrapper over cafe_plugin.h. No exceptions, no RTTI,
//          no allocation: string views, bounded log formatting, typed ConVar and
//          entity handles, callback table.
//
//=============================================================================//
#ifndef CAFE_PLUGIN_HPP
#define CAFE_PLUGIN_HPP

#include "cafe_plugin.h"

namespace cafe
{

struct Str
{
	const char* data;
	uint32_t size;

	constexpr Str() : data(nullptr), size(0) {}
	constexpr Str(const char* s, uint32_t n) : data(s), size(n) {}
	template <uint32_t N>
	constexpr Str(const char (&s)[N]) : data(s), size(N - 1) {}

	static Str Of(const char* s)
	{
		if (!s)
			return Str();
		uint32_t n = 0;
		while (s[n])
			++n;
		return Str(s, n);
	}

	bool Empty() const { return size == 0; }
};

inline int32_t Log(Str msg, int32_t level = CAFE_LOG_INFO)
{
	return cafe_log(level, msg.data, msg.size);
}

// Bounded text builder: fixed storage, no allocation, no stdio.
struct Buf
{
	static const uint32_t kCap = 512;
	char data[kCap + 1];
	uint32_t len;

	Buf() : data(), len(0) { data[0] = 0; }

	void Append(char c)
	{
		if (len < kCap)
		{
			data[len++] = c;
			data[len] = 0;
		}
	}

	void Append(Str s)
	{
		for (uint32_t i = 0; i < s.size && len < kCap; ++i)
			Append(s.data[i]);
	}

	void AppendNumber(uint64_t v, bool neg, uint32_t base)
	{
		char digits[24];
		uint32_t n = 0;
		do
		{
			const uint32_t d = (uint32_t)(v % base);
			digits[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
			v /= base;
		} while (v && n < sizeof(digits));
		if (neg)
			Append('-');
		while (n)
			Append(digits[--n]);
	}

	Str Text() const { return Str(data, len); }
};

namespace detail
{

inline bool IsHex(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

class Fmt
{
public:
	Fmt(Buf& b, const char* f) : m_buf(b), m_p(f ? f : "") {}

	void Arg(Str s) { WriteSpec(s); }
	void Arg(const char* s) { WriteSpec(Str::Of(s)); }
	void Arg(char* s) { WriteSpec(Str::Of(s)); }
	void Arg(char c) { WriteSpecChar(c); }
	void Arg(bool v) { WriteSpec(Str(v ? "true" : "false", v ? 4u : 5u)); }
	void Arg(int v) { WriteSpecNumber((uint64_t)(v < 0 ? -(int64_t)v : (int64_t)v), v < 0, 10); }
	void Arg(unsigned int v) { WriteSpecNumber(v, false, 10); }
	void Arg(long v) { WriteSpecNumber((uint64_t)(v < 0 ? -v : v), v < 0, 10); }
	void Arg(unsigned long v) { WriteSpecNumber(v, false, 10); }
	void Arg(long long v) { WriteSpecNumber((uint64_t)(v < 0 ? -(v + 1) + 1 : v), v < 0, 10); }
	void Arg(unsigned long long v) { WriteSpecNumber(v, false, 10); }

	void Finish()
	{
		while (*m_p)
		{
			if (m_p[0] == '%' && m_p[1] == '%')
			{
				m_buf.Append('%');
				m_p += 2;
				continue;
			}
			m_buf.Append(*m_p++);
		}
	}

private:
	bool NextSpec(char& spec, int& width, bool& left, bool& upper)
	{
		width = 0;
		left = false;
		upper = false;
		while (*m_p)
		{
			if (*m_p != '%')
			{
				m_buf.Append(*m_p++);
				continue;
			}
			const char* q = m_p + 1;
			if (*q == '%')
			{
				m_buf.Append('%');
				m_p = q + 1;
				continue;
			}
			if (*q == '-')
			{
				left = true;
				++q;
			}
			while (*q >= '0' && *q <= '9')
			{
				width = width * 10 + (*q - '0');
				++q;
			}
			if (!*q)
			{
				m_p = q;
				return false;
			}
			spec = *q;
			m_p = q + 1;
			return true;
		}
		return false;
	}

	void Pad(int width, uint32_t used, bool left)
	{
		for (int i = (int)used; i < width; ++i)
		{
			if (!left)
				m_buf.Append(' ');
		}
	}

	void PadAfter(int width, uint32_t used, bool left)
	{
		for (int i = (int)used; i < width; ++i)
		{
			if (left)
				m_buf.Append(' ');
		}
	}

	void Emit(char spec, int width, bool left, bool upper)
	{
		Buf piece;
		piece.Append('%');
		if (left)
			piece.Append('-');
		if (width > 0)
			piece.AppendNumber((uint64_t)width, false, 10);
		if (upper && spec >= 'a' && spec <= 'z')
			spec = (char)(spec - 'a' + 'A');
		piece.Append(spec);
		WriteRaw(piece.Text(), width, left);
	}

	void WriteRaw(Str text, int width, bool left)
	{
		Pad(width, text.size, left);
		m_buf.Append(text);
		PadAfter(width, text.size, left);
	}

	void WriteSpec(Str text)
	{
		char spec = 0;
		int width = 0;
		bool left = false, upper = false;
		if (!NextSpec(spec, width, left, upper))
			return;
		if (spec != 's')
		{
			Emit(spec, width, left, upper);
			return;
		}
		WriteRaw(text, width, left);
	}

	void WriteSpecChar(char c)
	{
		char spec = 0;
		int width = 0;
		bool left = false, upper = false;
		if (!NextSpec(spec, width, left, upper))
			return;
		if (spec != 'c')
		{
			Emit(spec, width, left, upper);
			return;
		}
		Str one(&c, 1);
		WriteRaw(one, width, left);
	}

	void WriteSpecNumber(uint64_t v, bool neg, uint32_t base)
	{
		char spec = 0;
		int width = 0;
		bool left = false, upper = false;
		if (!NextSpec(spec, width, left, upper))
			return;
		if (spec == 'x')
			base = 16;
		else if (spec == 'X')
		{
			base = 16;
			upper = true;
		}
		else if (spec == 'o')
			base = 8;
		else if (spec != 'd' && spec != 'i' && spec != 'u')
		{
			Emit(spec, width, left, upper);
			return;
		}
		Buf text;
		const uint32_t start = text.len;
		text.AppendNumber(v, neg && spec != 'u', base);
		if (upper)
		{
			for (uint32_t i = start; i < text.len; ++i)
				if (text.data[i] >= 'a' && text.data[i] <= 'f')
					text.data[i] = (char)(text.data[i] - 'a' + 'A');
		}
		WriteRaw(Str(text.data + start, text.len - start), width, left);
	}

	Buf& m_buf;
	const char* m_p;
};

} // namespace detail

// Formats at most Buf::kCap bytes; anything past it is dropped.
template <typename... Args>
inline Str Format(Buf& b, const char* fmt, const Args&... args)
{
	detail::Fmt f(b, fmt);
	int unused[] = { 0, ((void)f.Arg(args), 0)... };
	(void)unused;
	f.Finish();
	return b.Text();
}

template <typename... Args>
inline int32_t LogFmt(int32_t level, const char* fmt, const Args&... args)
{
	Buf b;
	return Log(Format(b, fmt, args...), level);
}

// A ConVar registered by this plugin; an invalid handle reads zero and writes nothing.
class ConVar
{
public:
	ConVar() : m_handle(-1) {}

	static ConVar Register(Str name, Str def, Str help, int32_t flags = 0)
	{
		ConVar v;
		v.m_handle = cafe_convar_register(name.data, name.size, def.data, def.size, help.data, help.size, flags);
		return v;
	}

	bool Valid() const { return m_handle >= 0; }
	int32_t Handle() const { return m_handle; }
	int32_t GetInt() const { return m_handle >= 0 ? cafe_convar_get_int(m_handle) : 0; }
	float GetFloat() const { return m_handle >= 0 ? cafe_convar_get_float(m_handle) : 0.0f; }
	int32_t GetString(char* buf, uint32_t cap) const
	{
		return m_handle >= 0 ? cafe_convar_get_string(m_handle, buf, cap) : CAFE_DENIED;
	}
	int32_t GetString(Str& out) const
	{
		Buf b;
		const int32_t rc = GetString(b.data, Buf::kCap);
		out = Str(b.data, rc > 0 ? (uint32_t)rc : 0u);
		return rc;
	}
	bool Set(Str value) const
	{
		return m_handle >= 0 && cafe_convar_set_string(m_handle, value.data, value.size) == CAFE_OK;
	}

private:
	int32_t m_handle;
};

// A typed console command id, registered in cafe_plugin_init.
class Command
{
public:
	static bool Register(Str name, Str help, int32_t id)
	{
		return cafe_concommand_register(name.data, name.size, help.data, help.size, id) == CAFE_OK;
	}

	int32_t ArgCount() const { return cafe_cmd_argc(); }
	bool Arg(int32_t i, char* buf, uint32_t cap) const { return cafe_cmd_arg(i, buf, cap) >= 0; }
};

// An opaque entity handle: re-checked by the host on every call.
class Ent
{
public:
	Ent() : m_value(0) {}
	explicit Ent(CafeEnt value) : m_value(value) {}

	CafeEnt Handle() const { return m_value; }
	bool Valid() const { return m_value != 0 && cafe_ent_valid(m_value) == 1; }
	int32_t Health() const { return m_value ? cafe_ent_health(m_value) : CAFE_NOTFOUND; }
	int32_t Team() const { return m_value ? cafe_ent_team(m_value) : CAFE_NOTFOUND; }
	bool Origin(float out[3]) const
	{
		return m_value != 0 && cafe_ent_origin(m_value, out, 12) == CAFE_OK;
	}
	int32_t SetHealth(int32_t hp) const { return m_value ? cafe_ent_set_health(m_value, hp) : CAFE_NOTFOUND; }

	static Ent LocalPlayer() { return Ent(cafe_local_player()); }
	static Ent Player(int32_t slot) { return Ent(cafe_player_ent(slot)); }

private:
	CafeEnt m_value;
};

// Plugin to plugin: find a loaded peer and queue it bytes.
inline int32_t FindPlugin(Str id)
{
	return cafe_plugin_find(id.data, id.size);
}

inline int32_t SendPlugin(Str id, const void* data, uint32_t len)
{
	return cafe_plugin_send(id.data, id.size, data, len);
}

inline int32_t SendPlugin(Str id, Str text)
{
	return SendPlugin(id, text.data, text.size);
}

// The message being delivered to on_plugin_message.
inline Str PluginMessageFrom()
{
	const int32_t n = cafe_plugin_message_from(0, 0);
	if (n <= 0 || (uint32_t)n >= Buf::kCap)
		return Str();
	static char s_from[Buf::kCap];
	cafe_plugin_message_from(s_from, (uint32_t)n + 1);
	return Str(s_from, (uint32_t)n);
}

inline int32_t PluginMessageRead(void* buf, uint32_t cap)
{
	return cafe_plugin_message_read(buf, cap);
}

inline int32_t PluginMessageLength()
{
	return cafe_plugin_message_read(0, 0);
}

struct Callbacks
{
	int32_t (*plugin_init)(void);
	int32_t (*plugin_shutdown)(void);
	int32_t (*on_level_init)(void);
	int32_t (*on_level_shutdown)(void);
	int32_t (*on_frame)(void);
	int32_t (*on_client_connect)(int32_t slot);
	int32_t (*on_client_disconnect)(int32_t slot);
	int32_t (*on_chat)(int32_t slot, int32_t teamOnly);
	int32_t (*on_usercmd)(int32_t slot);
	int32_t (*on_net)(int32_t slot);
	int32_t (*on_native)(int32_t vm, int32_t fnId);
	int32_t (*on_command)(int32_t cmdId);
	int32_t (*on_timer)(int32_t id);
	int32_t (*on_http)(int32_t id, int32_t status, int32_t bodyLen);
	int32_t (*on_player_spawned)(int32_t slot);
	int32_t (*on_player_killed)(int32_t victimSlot, int32_t attackerSlot);
	int32_t (*on_damage)(uint32_t victimEnt, uint32_t attackerEnt, int32_t damageMilli);
	int32_t (*on_plugin_message)(int32_t from, int32_t len);
};

inline const Callbacks* g_callbacks = nullptr;

} // namespace cafe

// Defines every cafe_<callback> export from one cafe::Callbacks initializer, e.g.
//   CAFE_PLUGIN_HPP_CALLBACKS({ OnInit, OnShutdown, 0, 0, ... })
// On native, follow it with CAFE_NATIVE_ENTRY() in the same source file.
#define CAFE_PLUGIN_HPP_CALLBACKS(...) \
	namespace { const cafe::Callbacks* cafe_hpp_hooks() { static const cafe::Callbacks s_cb = __VA_ARGS__; return &s_cb; } } \
	extern "C" int32_t cafe_plugin_init(void) \
	{ \
		cafe::g_callbacks = cafe_hpp_hooks(); \
		return cafe::g_callbacks->plugin_init ? cafe::g_callbacks->plugin_init() : CAFE_ERR; \
	} \
	extern "C" int32_t cafe_plugin_shutdown(void) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->plugin_shutdown) ? cafe::g_callbacks->plugin_shutdown() : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_level_init(void) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_level_init) ? cafe::g_callbacks->on_level_init() : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_level_shutdown(void) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_level_shutdown) ? cafe::g_callbacks->on_level_shutdown() : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_frame(void) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_frame) ? cafe::g_callbacks->on_frame() : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_client_connect(int32_t slot) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_client_connect) ? cafe::g_callbacks->on_client_connect(slot) : 1; \
	} \
	extern "C" int32_t cafe_on_client_disconnect(int32_t slot) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_client_disconnect) ? cafe::g_callbacks->on_client_disconnect(slot) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_chat(int32_t slot, int32_t teamOnly) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_chat) ? cafe::g_callbacks->on_chat(slot, teamOnly) : 1; \
	} \
	extern "C" int32_t cafe_on_usercmd(int32_t slot) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_usercmd) ? cafe::g_callbacks->on_usercmd(slot) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_net(int32_t slot) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_net) ? cafe::g_callbacks->on_net(slot) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_native(int32_t vm, int32_t fnId) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_native) ? cafe::g_callbacks->on_native(vm, fnId) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_command(int32_t cmdId) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_command) ? cafe::g_callbacks->on_command(cmdId) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_timer(int32_t id) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_timer) ? cafe::g_callbacks->on_timer(id) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_http(int32_t id, int32_t status, int32_t bodyLen) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_http) ? cafe::g_callbacks->on_http(id, status, bodyLen) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_player_spawned(int32_t slot) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_player_spawned) ? cafe::g_callbacks->on_player_spawned(slot) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_player_killed(int32_t victimSlot, int32_t attackerSlot) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_player_killed) ? cafe::g_callbacks->on_player_killed(victimSlot, attackerSlot) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_damage(uint32_t victimEnt, uint32_t attackerEnt, int32_t damageMilli) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_damage) ? cafe::g_callbacks->on_damage(victimEnt, attackerEnt, damageMilli) : CAFE_OK; \
	} \
	extern "C" int32_t cafe_on_plugin_message(int32_t from, int32_t len) \
	{ \
		return (cafe::g_callbacks && cafe::g_callbacks->on_plugin_message) ? cafe::g_callbacks->on_plugin_message(from, len) : CAFE_OK; \
	}

#endif // CAFE_PLUGIN_HPP
