#ifndef CORE_S30_LOC_DISK_H
#define CORE_S30_LOC_DISK_H
//=============================================================================//
//
// Purpose: SDK localization on top of the S30 language pak: the named tokens of
// platform/localization/localization_<language>.txt and of every enabled mod's
// LocalizationFiles.
//
//=============================================================================//

// Early init: resolves the localizer and hooks its token lookup. The tokens are
// added on the first lookup, once the engine's localizer exists.
bool S30LocDisk_Install(void);

#endif // CORE_S30_LOC_DISK_H
