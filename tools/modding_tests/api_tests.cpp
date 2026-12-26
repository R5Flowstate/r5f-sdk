#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#include "pluginsystem/mod_script_api.h"
#include "pluginsystem/mod_script_consts.h"
#include "pluginsystem/chat_ui_api.h"
#include "pluginsystem/mod_settings.h"
#include "pluginsystem/engine_mod_manifest.h"

static int s_failed = 0;
static int s_ran = 0;

static void Check(const char* name, bool ok, const char* detail = "")
{
	++s_ran;
	if (ok)
		printf("PASS %s\n", name);
	else
	{
		++s_failed;
		printf("FAIL %s (%s)\n", name, detail);
	}
	fflush(stdout);
}

static std::string TokensText(const std::vector<std::string>& tokens)
{
	std::string out;
	for (const std::string& t : tokens)
	{
		if (!out.empty())
			out += "|";
		out += t;
	}
	return out;
}

static std::vector<std::string> CollectTokens(ModScriptHub& hub, int handle, size_t* pBatches = nullptr)
{
	std::vector<std::string> all;
	int nBatches = 0;
	for (;;)
	{
		std::vector<std::string> batch;
		hub.JsonTokenNext(handle, batch);
		++nBatches;
		if (batch.empty())
			break;
		for (const std::string& t : batch)
			all.push_back(t);
	}
	if (pBatches)
		*pBatches = static_cast<size_t>(nBatches);
	return all;
}

static void TestConsts()
{
	Check("const name ok", ModConsts_NameOk("HAS_TITANS", 10));
	Check("const name short", !ModConsts_NameOk("AB", 2));
	Check("const name lower", !ModConsts_NameOk("has_x", 5));
	Check("const name digit first", !ModConsts_NameOk("1ABC", 4));
	Check("const name reserved SERVER", !ModConsts_NameOk("SERVER", 6));
	Check("const name reserved FLOWSTATE_MOD_ID", !ModConsts_NameOk("FLOWSTATE_MOD_ID", 16));
	Check("const name reserved DEV", !ModConsts_NameOk("DEV", 3));
	Check("const name reserved prog", !ModConsts_NameOk("PC_PROG", 7));
	Check("const name reserved MAP_", !ModConsts_NameOk("MAP_TEST", 8));
	Check("const name reserved GAMEMODE_", !ModConsts_NameOk("GAMEMODE_X", 10));
	char n64[65];
	for (int i = 0; i < 64; ++i)
		n64[i] = i ? 'A' : 'Z';
	n64[64] = '\0';
	Check("const name 64", ModConsts_NameOk(n64, 64));
	Check("const name 65", !ModConsts_NameOk(n64, 65));

	Check("const target mod", ModConsts_TargetOk("R5Flowstate.Titans", 18));
	Check("const target plugin", ModConsts_TargetOk("plugin:radar", 12));
	Check("const target empty", !ModConsts_TargetOk("", 0));
	Check("const target plugin empty", !ModConsts_TargetOk("plugin:", 7));
	Check("const target slash", !ModConsts_TargetOk("a/b", 3));
	std::string id;
	Check("const target is plugin", ModConsts_IsPluginTarget("plugin:radar", id) && id == "radar");
	Check("const target not plugin", !ModConsts_IsPluginTarget("R5Flowstate.Titans", id));

	std::vector<ModConstValue_t> vals;
	ModConstValue_t v1;
	v1.name = "HAS_TITANS";
	v1.value = true;
	vals.push_back(v1);
	ModConstValue_t v2;
	v2.name = "HAS_RADAR";
	v2.value = true;
	vals.push_back(v2);
	vals[1].value = false;
	std::string out;
	Check("const rewrite directives and lines", ModConsts_Rewrite("\xEF\xBB\xBF// header\r\nuntyped\r\n#if HAS_TITANS && !HAS_RADAR\r\nx = HAS_TITANS\r\n", vals, "X.Y", true, out)
		&& out == "\xEF\xBB\xBF// header\r\nuntyped\r\n#if true && !false\r\nx = true\r\n", out.c_str());
	Check("const rewrite mod id", ModConsts_Rewrite("print( FLOWSTATE_MOD_ID )\n", vals, "X.Y", true, out)
		&& out == "print( \"X.Y\" )\n", out.c_str());
	Check("const rewrite leaves literals", ModConsts_Rewrite("f( \"HAS_RADAR\", 'HAS_RADAR', @\"a\"\"HAS_RADAR\" ) // HAS_RADAR\n/* HAS_RADAR\n*/ y = HAS_RADAR", vals, "X.Y", true, out)
		&& out == "f( \"HAS_RADAR\", 'HAS_RADAR', @\"a\"\"HAS_RADAR\" ) // HAS_RADAR\n/* HAS_RADAR\n*/ y = false", out.c_str());
	Check("const rewrite whole words", ModConsts_Rewrite("HAS_RADAR2 XHAS_RADAR t.HAS_RADAR HAS_RADAR", vals, "X.Y", true, out)
		&& out == "HAS_RADAR2 XHAS_RADAR t.HAS_RADAR false", out.c_str());
	Check("const rewrite open string", !ModConsts_Rewrite("x = \"HAS_RADAR\\", vals, "X.Y", true, out));
	const std::string absentText = "x = 1 // HAS_RADAR\n";
	std::string aout = "sentinel";
	Check("const rewrite nothing", !ModConsts_Rewrite(absentText, vals, "A.B", true, aout) && aout == "sentinel");
}

static void TestQuote()
{
	std::string q = ModScript_JsonQuote("a\"b\\c", 5);
	Check("quote basic", q == "\"a\\\"b\\\\c\"", q.c_str());
	q = ModScript_JsonQuote("a\nb\tc\r\b\f", 8);
	Check("quote controls", q == "\"a\\nb\\tc\\r\\b\\f\"", q.c_str());
	q = ModScript_JsonQuote("\x01", 1);
	Check("quote u0001", q == "\"\\u0001\"", q.c_str());
	q = ModScript_JsonQuote("\xC3\xA9", 2);
	Check("quote u00e9", q == "\"\\u00e9\"", q.c_str());
	q = ModScript_JsonQuote("\xF0\x9F\x98\x80", 4);
	Check("quote surrogate", q == "\"\\ud83d\\ude00\"", q.c_str());
	q = ModScript_JsonQuote("\x80", 1);
	Check("quote bad utf8", q == "\"\\ufffd\"", q.c_str());
	q = ModScript_JsonQuote("", 0);
	Check("quote empty", q == "\"\"", q.c_str());
}

static void TestTokens()
{
	ModScriptHub hub;
	const auto open = [&](const char* text) { return hub.JsonTokenOpen(text, strlen(text)); };

	int h = open("{}");
	Check("token open empty obj", h != 0);
	std::vector<std::string> toks = CollectTokens(hub, h);
	Check("token empty obj stream", TokensText(toks) == "{|}", TokensText(toks).c_str());
	std::vector<std::string> after;
	hub.JsonTokenNext(h, after);
	Check("token handle freed", after.empty());

	h = open("{\"a\":1,\"a\":2.5,\"b\":[true,false,null,\"x\"]}");
	toks = CollectTokens(hub, h);
	const std::string want = "{|ka|i1|ka|f2.5|kb|[|t|F|n|sx|]|}";
	Check("token stream complex", TokensText(toks) == want, TokensText(toks).c_str());

	h = open("-5");
	toks = CollectTokens(hub, h);
	Check("token negative int", TokensText(toks) == "i-5", TokensText(toks).c_str());

	h = open("1.0");
	toks = CollectTokens(hub, h);
	Check("token float one", toks.size() == 1 && toks[0] == "f1.0", TokensText(toks).c_str());

	h = open("2147483648");
	toks = CollectTokens(hub, h);
	Check("token big int float", toks.size() == 1 && toks[0][0] == 'f', TokensText(toks).c_str());
	if (toks.size() == 1 && toks[0][0] == 'f')
	{
		const float got = strtof(toks[0].c_str() + 1, nullptr);
		Check("token big int value", got >= 2147483647.0f && got <= 2147483649.0f);
	}

	Check("token bad text", open("not json") == 0);
	Check("token bad root", open("}{") == 0);
	Check("token nul string", open("\"a\\u0000b\"") == 0);
	Check("token float overflow", open("1e40") == 0);

	std::string deep32, deep33;
	for (int i = 0; i < 32; ++i)
		deep32 += "[";
	deep32 += "1";
	for (int i = 0; i < 32; ++i)
		deep32 += "]";
	for (int i = 0; i < 33; ++i)
		deep33 += "[";
	deep33 += "1";
	for (int i = 0; i < 33; ++i)
		deep33 += "]";
	h = open(deep32.c_str());
	Check("token depth 32 ok", h != 0);
	hub.JsonTokenClose(h);
	Check("token depth 33 refused", open(deep33.c_str()) == 0);

	std::string huge(MODSCRIPT_JSON_TEXT_MAX + 1, ' ');
	Check("token 1 MiB cap", hub.JsonTokenOpen(huge.data(), huge.size()) == 0);

	int handles[4];
	bool bAll = true;
	for (int i = 0; i < 4; ++i)
	{
		handles[i] = open("[]");
		bAll &= handles[i] != 0;
	}
	Check("token four handles", bAll);
	Check("token fifth refused", open("[]") == 0);
	hub.JsonTokenClose(handles[0]);
	h = open("[]");
	Check("token reopened", h != 0);
	hub.JsonTokenClose(h);

	std::string many = "[";
	for (int i = 0; i < 2500; ++i)
		many += (i ? ",0" : "0");
	many += "]";
	h = open(many.c_str());
	Check("token many opens", h != 0, std::to_string(h).c_str());
	if (h != 0)
	{
		std::vector<std::string> batch;
		hub.JsonTokenNext(h, batch);
		Check("token batch cap", batch.size() == MODSCRIPT_TOKEN_BATCH, std::to_string(batch.size()).c_str());
		Check("token batch first", !batch.empty() && batch[0] == "[");
		size_t nBatches = 0;
		toks = CollectTokens(hub, h, &nBatches);
		Check("token many tail", !toks.empty() && toks.back() == "]");
	}
}

static void TestConNames()
{
	Check("con name ok", ModScript_ConNameOk("fstest_cmd", 10));
	Check("con name short", !ModScript_ConNameOk("ab", 2));
	Check("con name upper", !ModScript_ConNameOk("BadName", 7));
	Check("con name dash", !ModScript_ConNameOk("bad-name", 8));
	Check("con name 64", ModScript_ConNameOk("abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz01", 64));
	Check("con name 65", !ModScript_ConNameOk("abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz012", 65));
}

static void TestConHub()
{
	ModScriptConHub hub;
	Check("hub register new", hub.Register(1, "abc_cmd") == 2);
	Check("hub register same vm dup", hub.Register(1, "abc_cmd") == 0);
	Check("hub register other vm reuse", hub.Register(2, "abc_cmd") == 1);
	Check("hub vm has", hub.VmHas(1, "abc_cmd") && !hub.VmHas(1, "xyz_cmd"));
	hub.ResetVm(1);
	Check("hub reset vm", !hub.VmHas(1, "abc_cmd") && hub.VmHas(2, "abc_cmd"));
	Check("hub re-register after reset", hub.Register(1, "abc_cmd") == 1);

	std::vector<std::string> args;
	for (int i = 0; i < 33; ++i)
		args.push_back("a");
	Check("hub args cap", !hub.Queue("abc_cmd", args));
	args.clear();
	std::string big(MODSCRIPT_CON_MAX_LINE, 'x');
	args.push_back(big);
	Check("hub line cap", !hub.Queue("abc_cmd", args));

	args.clear();
	args.push_back("one");
	args.push_back("two");
	Check("hub queue ok", hub.Queue("abc_cmd", args));
	ModScriptConLine_t line;
	Check("hub pop", hub.Pop(line) && line.name == "abc_cmd" && line.args.size() == 2 && line.args[1] == "two");
	Check("hub pop empty", !hub.Pop(line));

	hub.SetStaged(2, args);
	Check("hub staged", hub.Staged(2).size() == 2 && hub.Staged(2)[0] == "one");
	hub.ClearStaged(2);
	Check("hub staged clear", hub.Staged(2).empty());

	bool bFull = true;
	int nQueued = 0;
	for (int i = 0; i < 64; ++i)
	{
		if (hub.Queue("abc_cmd", std::vector<std::string>()))
			++nQueued;
		else
			bFull = false;
	}
	Check("hub queue cap", bFull && nQueued == 64 && !hub.Queue("abc_cmd", std::vector<std::string>()));

	ModScriptConHub capHub;
	bool bCap = true;
	for (int i = 0; i < 128; ++i)
	{
		char name[32];
		snprintf(name, sizeof(name), "name_%03d", i);
		bCap &= capHub.Register(1, name) == 2;
	}
	Check("hub 128 names", bCap);
	Check("hub 129 refused", capHub.Register(1, "name_128") == 0);
}

static void PutU8(std::string& out, uint8_t v) { out.push_back(static_cast<char>(v)); }
static void PutSeg(std::string& out, uint8_t flags, uint8_t r, uint8_t g, uint8_t b, const std::string& text)
{
	PutU8(out, 0);
	PutU8(out, flags);
	PutU8(out, r);
	PutU8(out, g);
	PutU8(out, b);
	PutU8(out, 0);
	PutU8(out, 0);
	PutU8(out, 0);
	PutU8(out, 0);
	PutU8(out, static_cast<uint8_t>(text.size()));
	out += text;
}

static void TestChatUi()
{
	const char* bad = "a\x80";
	Check("utf8 bad lead", !ChatUi_IsValidUtf8(bad, 2));
	Check("utf8 ascii", ChatUi_IsValidUtf8("hello", 5));
	Check("utf8 eacute", ChatUi_IsValidUtf8("\xC3\xA9", 2));
	Check("utf8 surrogate", !ChatUi_IsValidUtf8("\xED\xA0\x80", 3));
	Check("utf8 truncated", !ChatUi_IsValidUtf8("\xE2\x82", 2));

	std::string cutIn(127, 'a');
	cutIn += "\xC3\xA9";
	Check("utf8 cut boundary", ChatUi_CutUtf8(cutIn, 128) == std::string(127, 'a'));
	Check("utf8 cut under", ChatUi_CutUtf8("abc", 5) == "abc");

	Check("chat icons blocked", ChatUi_HasBlockedIcons("\xF3\xB0\x80\x80", 4));
	Check("chat icons plain", !ChatUi_HasBlockedIcons("abc", 3));
	Check("chat control blocked", ChatUi_HasBadControl("a\x01", 2));
	Check("chat tab allowed", !ChatUi_HasBadControl("a\tb", 3));
	std::string checked;
	const char* why = "";
	Check("chat validate ok", ChatUi_ValidateChatText("abc", 3, false, 255, checked, &why) && checked == "abc");
	Check("chat validate utf8", !ChatUi_ValidateChatText(bad, 2, false, 255, checked, &why) && !strcmp(why, "utf8"));
	Check("chat validate control", !ChatUi_ValidateChatText("a\x02", 2, false, 255, checked, &why) && !strcmp(why, "control"));
	std::string big(300, 'b');
	Check("chat validate cap", ChatUi_ValidateChatText(big.c_str(), big.size(), true, 255, checked, &why) && checked.size() == 255);

	std::vector<std::string> parts;
	std::string splitIn(130, 'a');
	Check("split 64", ChatUi_SplitText(splitIn, 64, 8, parts) == 3 && parts[0].size() == 64 && parts[2].size() == 2);
	std::string utfSplit = std::string(63, 'a') + "\xC3\xA9" + "zz";
	Check("split utf8", ChatUi_SplitText(utfSplit, 64, 8, parts) == 2 && parts[0] == std::string(63, 'a')
		&& parts[1] == "\xC3\xA9zz");
	std::string many(600, 'c');
	Check("split max 8", ChatUi_SplitText(many, 64, 8, parts) == 8);

	ChatBuilderSeg_t segs[kChatBuilderMaxSegments];
	memset(segs, 0, sizeof(segs));
	Check("segments build", ChatUi_BuildSegments("abc", 1, 2, 3, segs, kChatBuilderMaxSegments) == 1
		&& segs[0].textLen == 3 && segs[0].r == 1 && (segs[0].flags & CHATBUILDER_F_NEWLINE));
	std::string longSeg(70, 'd');
	int nSegs = ChatUi_BuildSegments(longSeg.c_str(), 9, 8, 7, segs, kChatBuilderMaxSegments);
	Check("segments split 64", nSegs == 2 && segs[0].textLen == 64 && segs[1].textLen == 6
		&& !(segs[1].flags & CHATBUILDER_F_NEWLINE));

	std::string payload;
	PutU8(payload, CHATBUILDER_SF_PLAYERCHAT);
	PutU8(payload, 3);
	PutU8(payload, 7);
	PutSeg(payload, CHATBUILDER_F_NEWLINE, 110, 190, 255, "Alice: ");
	PutSeg(payload, 0, 255, 255, 255, "hello ");
	PutSeg(payload, 0, 255, 255, 255, "world");
	ChatUiChatBuilderMsg msg;
	Check("chatbuilder parse", ChatUi_ParseChatBuilder(reinterpret_cast<const uint8_t*>(payload.data()),
		static_cast<int>(payload.size()), msg));
	Check("chatbuilder split name", msg.bIsPlayerChat && msg.nSenderSlot == 7 && msg.senderName == "Alice"
		&& msg.text == "hello world" && msg.displayText == "Alice: hello world" && msg.bIsTeam);
	Check("chatbuilder runs keep colours", msg.runs.size() == 3 && msg.runs[0].r == 110 && msg.runs[0].b == 255
		&& msg.runs[0].text == "Alice: " && msg.runs[2].g == 255 && msg.runs[2].text == "world");
	Check("chatbuilder truncated", !ChatUi_ParseChatBuilder(reinterpret_cast<const uint8_t*>(payload.data()),
		static_cast<int>(payload.size()) - 1, msg));

	std::string styled;
	PutU8(styled, 0);
	PutU8(styled, 2);
	PutU8(styled, 0);
	PutSeg(styled, CHATBUILDER_F_NEWLINE, 1, 2, 3, "one");
	const size_t nSecond = styled.size();
	PutSeg(styled, CHATBUILDER_F_NEWLINE, 4, 5, 6, "two");
	styled[nSecond] = static_cast<char>(CHATBUILDER_OP_RAINBOW);
	styled[nSecond + 5] = static_cast<char>(0x40); // 8000 ms
	styled[nSecond + 6] = static_cast<char>(0x1F);
	styled[nSecond + 7] = static_cast<char>(0xFF); // over the cap
	styled[nSecond + 8] = static_cast<char>(0xFF);
	Check("chatbuilder styles", ChatUi_ParseChatBuilder(reinterpret_cast<const uint8_t*>(styled.data()),
		static_cast<int>(styled.size()), msg) && msg.runs.size() == 2 && msg.runs[0].sustainMs == 0
		&& !msg.runs[0].bRainbow && msg.runs[1].bRainbow && msg.runs[1].bNewLine && msg.runs[1].sustainMs == 8000
		&& msg.runs[1].fadeMs == kChatBuilderMaxFadeMs && msg.runs[1].text == "two" && msg.text == "one two");

	std::string adminPayload;
	PutU8(adminPayload, CHATBUILDER_SF_ADMIN);
	PutU8(adminPayload, 1);
	PutU8(adminPayload, 0);
	PutSeg(adminPayload, CHATBUILDER_F_NEWLINE, 255, 255, 255, "server down");
	Check("chatbuilder admin", ChatUi_ParseChatBuilder(reinterpret_cast<const uint8_t*>(adminPayload.data()),
		static_cast<int>(adminPayload.size()), msg) && msg.bIsAdmin && !msg.bIsPlayerChat && msg.text == "server down");

	std::string say;
	PutU8(say, 3);
	say += "hi";
	PutU8(say, 0);
	PutU8(say, 1);
	ChatUiSayTextMsg sayMsg;
	Check("saytext parse", ChatUi_ParseSayText(reinterpret_cast<const uint8_t*>(say.data()),
		static_cast<int>(say.size()), sayMsg) && sayMsg.nSenderSlot == 3 && sayMsg.text == "hi" && sayMsg.bIsTeam);
	Check("saytext bad", !ChatUi_ParseSayText(reinterpret_cast<const uint8_t*>(say.data()), 1, sayMsg));

	ChatUiBucket bucket(10.0, 4.0);
	bool bOk = true;
	for (int i = 0; i < 10; ++i)
		bOk &= bucket.Take(100.0);
	Check("bucket burst 10", bOk && !bucket.Take(100.0));
	Check("bucket refill one", !bucket.Take(100.1) && bucket.Take(100.25) && !bucket.Take(100.25));
	bool bRefill = true;
	for (int i = 0; i < 11; ++i)
	{
		const bool bTake = bucket.Take(200.0);
		if (i < 10)
			bRefill &= bTake;
		else
			bRefill &= !bTake;
	}
	Check("bucket refill cap", bRefill);
	bucket.Reset();
	Check("bucket reset", bucket.Take(200.0));
	bucket.ResetIfChanged(55);
	Check("bucket fingerprint reset", bucket.Take(200.0));

	ChatUiSlotBuckets slots(20.0, 10.0);
	bool bSlotOk = true;
	for (int i = 0; i < 20; ++i)
		bSlotOk &= slots.Take(2, 111, 10.0);
	Check("slot burst 20", bSlotOk && !slots.Take(2, 111, 10.0));
	Check("slot refill", slots.Take(2, 111, 10.2));
	Check("slot fingerprint", slots.Take(2, 222, 10.1));
	slots.ResetSlot(2);
	Check("slot reset", slots.Take(2, 222, 10.1));

	ChatUiCommand cmd;
	Check("cmd parse", ChatUi_ParseBangCommand("!Foo bar  baz", cmd) && cmd.name == "foo"
		&& cmd.args.size() == 2 && cmd.args[0] == "bar" && cmd.args[1] == "baz" && !cmd.bTooManyArgs);
	Check("cmd parse spaces", ChatUi_ParseBangCommand("!  foo", cmd) && cmd.name == "foo" && cmd.args.empty());
	Check("cmd parse quoted", ChatUi_ParseBangCommand("!foo \"a b\" c", cmd) && cmd.args.size() == 2 && cmd.args[0] == "a b");
	Check("cmd parse not bang", !ChatUi_ParseBangCommand("hello", cmd));
	Check("cmd parse bare bang", !ChatUi_ParseBangCommand("!   ", cmd));
	Check("cmd name ok", ChatUi_CommandNameOk("vote", 4));
	Check("cmd name bad", !ChatUi_CommandNameOk("Bad", 3) && !ChatUi_CommandNameOk("a-b", 3));
	std::string tooMany = "!foo";
	for (int i = 0; i < 33; ++i)
		tooMany += " a";
	Check("cmd parse too many", ChatUi_ParseBangCommand(tooMany.c_str(), cmd) && cmd.bTooManyArgs && cmd.args.size() == 32);
}

static void TestModSettings()
{
	ModSettingRaw_t raw;
	ModSetting_t out;
	std::string reason;

	raw.hasBlock = true;
	raw.type = "toggle";
	raw.label = "Hit marker";
	raw.category = "HUD";
	raw.order = "10";
	Check("setting toggle ok", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK
		&& out.type == MOD_SETTING_TOGGLE && out.label == "Hit marker" && out.category == "HUD"
		&& out.min == 0.0f && out.max == 1.0f && out.step == 1.0f && out.order == 10);

	raw = ModSettingRaw_t();
	raw.hasBlock = true;
	raw.type = "enum";
	raw.label = "Size";
	raw.options = "Off|Small|Large";
	Check("setting enum ok", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK
		&& out.options.size() == 3 && out.options[1] == "Small" && out.max == 2.0f);

	raw = ModSettingRaw_t();
	raw.hasBlock = true;
	raw.type = "enum";
	raw.label = "Size";
	raw.options = "A|B|C|D|E|F|G|H|I|J|K|L|M|N|O|P|Q|R|S|T|U|V|W|X|Y|Z|AA|AB|AC|AD|AE|AF|AG";
	Check("setting enum 33 options", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);
	raw.options = "A|";
	Check("setting enum empty option", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);
	raw.options = "";
	Check("setting enum no options", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);

	raw = ModSettingRaw_t();
	raw.hasBlock = true;
	raw.type = "slider";
	raw.label = "Speed";
	raw.step = "0.1";
	raw.hasMin = true;
	raw.hasMax = true;
	raw.min = 0.0f;
	raw.max = 1.0f;
	Check("setting slider ok", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK
		&& out.type == MOD_SETTING_SLIDER && out.step == 0.1f && out.min == 0.0f && out.max == 1.0f);
	raw.step = "0";
	Check("setting slider step 0", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);
	raw.step = "nan";
	Check("setting slider step nan", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);
	raw.step = "0.1";
	raw.max = 0.0f;
	Check("setting slider min not < max", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);
	raw.max = 1.0f;
	raw.hasMin = false;
	Check("setting slider no min", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);

	raw = ModSettingRaw_t();
	raw.hasBlock = true;
	raw.type = "int";
	raw.label = "Count";
	raw.hasMin = true;
	raw.hasMax = true;
	raw.min = 0.0f;
	raw.max = 10.0f;
	Check("setting int ok", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK
		&& out.type == MOD_SETTING_INT && out.step == 1.0f && out.hasMin && out.hasMax);
	raw.step = "2";
	Check("setting int step", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK && out.step == 2.0f);
	raw.min = 10.0f;
	raw.max = 0.0f;
	Check("setting int bad bounds", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);

	raw = ModSettingRaw_t();
	raw.hasBlock = true;
	raw.type = "float";
	raw.label = "Scale";
	raw.hasMin = true;
	raw.hasMax = true;
	raw.min = -1.0f;
	raw.max = 1.0f;
	raw.step = "0.25";
	Check("setting float ok", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK
		&& out.type == MOD_SETTING_FLOAT && out.step == 0.25f && out.min == -1.0f);

	raw = ModSettingRaw_t();
	raw.hasBlock = true;
	raw.type = "text";
	raw.label = "Name";
	Check("setting text ok", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK && out.type == MOD_SETTING_TEXT);
	raw.type = "color";
	Check("setting color ok", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK && out.type == MOD_SETTING_COLOR);
	raw.type = "nonsense";
	Check("setting unknown type", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);

	raw = ModSettingRaw_t();
	raw.hasBlock = true;
	raw.type = "toggle";
	raw.label = "";
	Check("setting empty label", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);
	raw.label.assign(65, 'a');
	Check("setting label 65", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);
	raw.label = "Ok";
	raw.category.assign(33, 'c');
	Check("setting category 33", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);
	raw.category = "Ok";
	raw.order = "12x";
	Check("setting bad order", ModSetting_Validate(raw, out, reason) == MOD_SETTING_BAD);
	raw.order = "12";

	raw = ModSettingRaw_t();
	raw.hidden = true;
	raw.hasBlock = true;
	raw.type = "toggle";
	raw.label = "Hidden";
	Check("setting hidden", ModSetting_Validate(raw, out, reason) == MOD_SETTING_NONE);

	// Inference without a Setting block.
	raw = ModSettingRaw_t();
	raw.label = "fs_toggle";
	raw.helpText = "Toggle";
	raw.defaultValue = "1";
	raw.flags = MOD_SETTING_FLAG_ARCHIVE;
	raw.hasMin = true;
	raw.hasMax = true;
	raw.min = 0.0f;
	raw.max = 1.0f;
	Check("setting infer toggle", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK
		&& out.type == MOD_SETTING_TOGGLE && out.label == "fs_toggle" && out.helpText == "Toggle");
	raw.defaultValue = "2";
	Check("setting infer slider from bounds", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK
		&& out.type == MOD_SETTING_SLIDER && out.step == 0.1f);
	raw.hasMin = false;
	raw.hasMax = false;
	Check("setting infer text", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK && out.type == MOD_SETTING_TEXT);
	raw.helpText = "";
	Check("setting infer no help", ModSetting_Validate(raw, out, reason) == MOD_SETTING_NONE);
	raw.helpText = "Has help";
	raw.flags = 0;
	Check("setting infer not archived", ModSetting_Validate(raw, out, reason) == MOD_SETTING_NONE);
	raw.flags = MOD_SETTING_FLAG_ARCHIVE_PLAYERPROFILE;
	raw.hasMin = true;
	raw.hasMax = true;
	raw.min = 0.0f;
	raw.max = 10.0f;
	Check("setting infer slider step 1", ModSetting_Validate(raw, out, reason) == MOD_SETTING_OK
		&& out.type == MOD_SETTING_SLIDER && out.step == 1.0f);

	double snapped = 0.0;
	Check("clamp below", ModSetting_ClampStep(-5.0, 0.0, 10.0, 0.3, snapped) && snapped == 0.0);
	Check("clamp above", ModSetting_ClampStep(50.0, 0.0, 10.0, 0.3, snapped) && snapped == 9.9);
	Check("snap 1.0 step 0.3", ModSetting_ClampStep(1.0, 0.0, 10.0, 0.3, snapped) && snapped > 0.899999 && snapped < 0.900001);
	Check("snap 1.05 step 0.3", ModSetting_ClampStep(1.05, 0.0, 10.0, 0.3, snapped) && snapped > 1.199999 && snapped < 1.200001);
	Check("snap no step", ModSetting_ClampStep(1.234, 0.0, 10.0, 0.0, snapped) && snapped == 1.234);
	Check("snap non finite", !ModSetting_ClampStep(std::nan(""), 0.0, 10.0, 1.0, snapped));
	Check("snap bad bounds", !ModSetting_ClampStep(1.0, 2.0, 1.0, 1.0, snapped));

	ModSettingRecord_t rec;
	rec.modId = "R5Flowstate.Test";
	rec.conVar = "fs_test_enum";
	rec.label = "Size";
	rec.category = "HUD";
	rec.options = "Off|Small|Large";
	rec.helpText = "Pick one";
	rec.defaultValue = "1";
	rec.type = MOD_SETTING_ENUM;
	rec.hasMin = true;
	rec.hasMax = true;
	rec.min = 0.0f;
	rec.max = 2.0f;
	rec.step = 1.0f;
	rec.order = 20;
	const std::string record = ModSetting_BuildRecord(rec);
	const std::vector<std::string> fields = [&record]()
	{
		std::vector<std::string> out;
		size_t nStart = 0;
		for (;;)
		{
			const size_t nEnd = record.find('\x1F', nStart);
			if (nEnd == std::string::npos)
			{
				out.push_back(record.substr(nStart));
				break;
			}
			out.push_back(record.substr(nStart, nEnd - nStart));
			nStart = nEnd + 1;
		}
		return out;
	}();
	Check("setting record fields", fields.size() == 12 && fields[0] == "R5Flowstate.Test"
		&& fields[1] == "fs_test_enum" && fields[2] == "Size" && fields[3] == "HUD"
		&& fields[4] == "enum" && fields[5] == "0" && fields[6] == "2" && fields[7] == "1"
		&& fields[8] == "20" && fields[9] == "Off|Small|Large" && fields[10] == "Pick one"
		&& fields[11] == "1");
	rec.label = "Bad\x1F" "label";
	rec.helpText = "Line\x1F" "break";
	const std::string cleaned = ModSetting_BuildRecord(rec);
	Check("setting record strips separator", cleaned.find('\x1F') != std::string::npos
		&& std::count(cleaned.begin(), cleaned.end(), '\x1F') == 11 && cleaned.find("Badlabel") != std::string::npos
		&& cleaned.find("Linebreak") != std::string::npos);

	std::string cfgName;
	std::string cfgValue;
	Check("config line quoted", ModSetting_ParseConfigLine("fs_test_int \"42\"\n", cfgName, cfgValue)
		&& cfgName == "fs_test_int" && cfgValue == "42");
	Check("config line spaces", ModSetting_ParseConfigLine("  fs_test_text \"hello world\"\r\n", cfgName, cfgValue)
		&& cfgName == "fs_test_text" && cfgValue == "hello world");
	Check("config line unquoted", ModSetting_ParseConfigLine("fs_test_int 7", cfgName, cfgValue)
		&& cfgName == "fs_test_int" && cfgValue == "7");
	Check("config line comment", !ModSetting_ParseConfigLine("// fs_test_int \"1\"", cfgName, cfgValue));
	Check("config line empty", !ModSetting_ParseConfigLine("   ", cfgName, cfgValue));
	Check("config line control", !ModSetting_ParseConfigLine("fs_test_int \"a\x01" "b\"", cfgName, cfgValue));
	std::string cfgOut;
	Check("config format", ModSetting_FormatConfigLine("fs_test_int", "42", cfgOut) && cfgOut == "fs_test_int \"42\"\n");
	Check("config format quote refused", !ModSetting_FormatConfigLine("fs_test_int", "a\"b", cfgOut));
	Check("config format newline refused", !ModSetting_FormatConfigLine("fs_test_int", "a\nb", cfgOut));
}

static void TestEngineMods()
{
	std::string sha(64, 'a');
	std::string good = "{\"id\":\"cafetest_mod__engine\",\"version\":\"1.0.0\",\"api\":1,\"products\":{\"client\":{\"file\":\"client.dll\",\"sha256\":\""
		+ sha + "\",\"size\":123,\"builds\":[1234]}}}";
	EngineModManifest_t m;
	std::string err;
	Check("engine manifest good", EngineMod_ParseManifest(good.c_str(), good.size(), m, err), err.c_str());
	Check("engine manifest id", m.id == "cafetest_mod__engine" && m.api == 1 && m.client.present && !m.server.present);
	Check("engine manifest fields", m.client.file == "client.dll" && m.client.size == 123 && m.client.builds.size() == 1);
	std::string bad = good;
	bad.replace(bad.find("client.dll"), 10, "client.js");
	Check("engine manifest bad file", !EngineMod_ParseManifest(bad.c_str(), bad.size(), m, err));
	bad = good;
	bad.replace(bad.find(sha), 64, std::string(64, 'z'));
	Check("engine manifest bad sha", !EngineMod_ParseManifest(bad.c_str(), bad.size(), m, err));
	Check("engine manifest id shape", EngineMod_IdOk("cafetest_mod__engine", 19) && !EngineMod_IdOk("Bad-Id", 6));
	Check("engine file shape", EngineMod_FileNameOk("client.dll", 10) && !EngineMod_FileNameOk("../a.dll", 9));
	std::string pol = "{\"v\":1,\"enabled\":true,\"approvals\":[{\"id\":\"cafetest_mod__engine\",\"version\":\"1.0.0\",\"product\":\"client\",\"sha256\":\""
		+ sha + "\",\"date\":\"2026-12-22\"}]}";
	EngineModPolicy_t p;
	Check("engine policy good", EngineMod_ParsePolicy(pol.c_str(), pol.size(), p, err), err.c_str());
	Check("engine policy approved", p.enabled && EngineMod_Approved(p, "cafetest_mod__engine", "1.0.0", "client", sha.c_str()));
	Check("engine policy product mismatch", !EngineMod_Approved(p, "cafetest_mod__engine", "1.0.0", "server", sha.c_str()));
	bad = pol;
	bad.replace(bad.find("2026-12-22"), 10, "2026-13-99");
	Check("engine policy bad date", !EngineMod_ParsePolicy(bad.c_str(), bad.size(), p, err));
	char tok[48];
	Check("engine attest format", EngineMod_FormatAttestToken("cafetest_mod__engine", "abcdef12", tok, sizeof(tok)));
	Check("engine attest parse", EngineMod_IsAttestToken(tok, strlen(tok)));
	char id[40];
	char s8[12];
	Check("engine attest parts", EngineMod_AttestTokenParts(tok, strlen(tok), id, sizeof(id), s8, sizeof(s8))
		&& std::string(id) == "cafetest_mod__engine" && std::string(s8) == "abcdef12");
	Check("engine attest bad", !EngineMod_IsAttestToken("e:bad@abc", 10));
	Check("engine mod file path escape refused", !ModFiles_PathOk("../platform/plugins/engine_mods.json", 39));
	Check("engine mod file absolute refused", !ModFiles_PathOk("/platform/plugins/engine_mods.json", 38));
}

int main()
{
	TestConsts();
	TestQuote();
	TestTokens();
	TestConNames();
	TestConHub();
	TestChatUi();
	TestModSettings();
	TestEngineMods();
	printf("RAN %d FAILED %d\n", s_ran, s_failed);
	return s_failed ? 1 : 0;
}
