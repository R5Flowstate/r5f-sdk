//=============================================================================//
//
// Purpose: Dedicated-server button bits for synthesized bot commands.
//
// public/game/shared/in_buttons.h carries Valve values for reload, sprint and
// zoom. These match the IN_ constants the dedi registers for script.
//
//=============================================================================//
#ifndef BOT_BUTTONS_H
#define BOT_BUTTONS_H

static constexpr int BOTBTN_RELOAD   = 0x00001000;
static constexpr int BOTBTN_USE_LONG = 0x00002000;
static constexpr int BOTBTN_SPEED    = 0x00008000;
static constexpr int BOTBTN_ZOOM     = 0x00010000;
static constexpr int BOTBTN_ZOOM_TOGGLE = 0x00020000;
static constexpr int BOTBTN_MELEE    = 0x00040000;
// Prone sits in the one free slot before the offhand block, which is where the
// dedi's input order puts it (offhand 0 follows at 0x100000).
static constexpr int BOTBTN_PRONE    = 0x00080000;
static constexpr int BOTBTN_OFFHAND0 = 0x00100000;
static constexpr int BOTBTN_OFFHAND1 = 0x00200000;
static constexpr int BOTBTN_OFFHAND2 = 0x00400000;
static constexpr int BOTBTN_OFFHAND3 = 0x00800000;
static constexpr int BOTBTN_OFFHAND4 = 0x01000000;
static constexpr int BOTBTN_DODGE    = 0x10000000;
static constexpr int BOTBTN_PING     = 0x40000000;

// The five ability slots a weighted trigger routes to, in slot order.
static constexpr int BOTBTN_ABILITY[5] =
{
	BOTBTN_OFFHAND0, BOTBTN_OFFHAND1, BOTBTN_OFFHAND2, BOTBTN_OFFHAND3, BOTBTN_OFFHAND4
};

#endif // BOT_BUTTONS_H
