#ifndef CORE_S30_SETTINGS_DISK_H
#define CORE_S30_SETTINGS_DISK_H
//=============================================================================//
//
// Purpose: settings (stgs) assets from JSON under platform/settings and
// mods/<id>/settings, served through the asset lookup on the S30 client.
//
//=============================================================================//

// Registers the disk resolver and the uniqueId lookup hook. Call before
// S30DatatableDisk_Install, which attaches the shared asset hook. Off with -s30_nosettings.
bool S30SettingsDisk_Install(void);

#endif // CORE_S30_SETTINGS_DISK_H
