#ifndef CORE_S30_NET_GUARD_H
#define CORE_S30_NET_GUARD_H
//=============================================================================//
//
// Purpose: default-deny network guard for the S30 client.
//
//=============================================================================//

// Refuses every connect / send / name lookup that is neither loopback nor
// allowed below, made by any module in the process, and logs it. Returns false
// when the hooks could not be committed; the client must then not run.
bool S30NetGuard_Install(void);
long S30NetGuard_BlockedCount(void);
// The unhooked ws2_32 entry, for code in this process that is not the bridge.
void* S30NetGuard_GetRawFn(const char* pszName);
struct sockaddr;
// A host the player or the SDK chose (connect target, master server): its name may
// resolve, and addresses it resolves to may be reached. A literal IP is allowed as is.
void S30NetGuard_AllowHost(const char* pszHost);
// Same, for a host a mod or plugin declares: the game's own service domains are refused.
void S30NetGuard_AllowModHost(const char* pszHost);
void S30NetGuard_AllowAddress(const struct sockaddr* pAddr);

#endif // CORE_S30_NET_GUARD_H
