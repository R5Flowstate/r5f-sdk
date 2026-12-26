#ifndef CORE_S30_DODGE_RULES_S30_H
#define CORE_S30_DODGE_RULES_S30_H
//=============================================================================//
//
// Purpose: predicts the dedi's airborne dodge rules on S30's own Jump.
//
//=============================================================================//

bool S30DodgeRules_Install(void);
// Registers bridge_dodge_rules. Needs the engine's ICvar.
void S30DodgeRules_RegisterConVars(void);

#endif // CORE_S30_DODGE_RULES_S30_H
