#ifndef CORE_S30_MOVE_TWINS_S30_H
#define CORE_S30_MOVE_TWINS_S30_H
//=============================================================================//
//
// Purpose: client prediction of the dedi's movement additions (auto bunny hop,
// Source trigger_push, Source ramp launch, jump rise hold), so the local player
// moves the way the server does instead of being corrected every command.
//
//=============================================================================//

// Hooks the S30 movement functions and queues the push-volume natives. Early init.
bool S30MoveTwins_Install(void);
// Registers the replicated sv_* convars the dedi drives. Needs the engine's ICvar.
void S30MoveTwins_RegisterConVars(void);

// Predicted-move callbacks. The pre callbacks run before each predicted FullWalkMove, the post
// callbacks after the walk and the extensions above. ctx is the movement context: the player at
// +0x08 and the move data at +0x10. Up to four of each, run in registration order.
typedef void (*MoveTwinsMoveFn_t)(void* ctx);
bool S30MoveTwins_AddPreMove(MoveTwinsMoveFn_t pfn);
bool S30MoveTwins_AddPostMove(MoveTwinsMoveFn_t pfn);

#endif // CORE_S30_MOVE_TWINS_S30_H
