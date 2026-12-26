#ifndef CORE_S30_SCRIPTS_DISK_H
#define CORE_S30_SCRIPTS_DISK_H
//=============================================================================//
//
// Purpose: the CLIENT and UI scripts from platform/scripts/vscripts on disk.
//
//=============================================================================//

// Early init. True when the merged folder is there and the reads are redirected.
bool S30ScriptsDisk_Install(void);

// -moddev: drop the spliced list and cached rewritten copies; the next VM
// compile reads disk again.
void S30ScriptsDisk_DevReload(void);

#endif // CORE_S30_SCRIPTS_DISK_H
