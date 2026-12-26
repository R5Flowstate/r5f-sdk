#ifndef ENGINE_SHARED_CLIENT_BUILD_H
#define ENGINE_SHARED_CLIENT_BUILD_H

// Sent in the connect userinfo by S30.1 clients. S21 clients send nothing, so a
// missing key means S21. A dedi serves one client build's datatable shapes.
#define CLIENT_BUILD_CONVAR "sdk_client_build"
#define CLIENT_BUILD_S30    "s30"

#endif // ENGINE_SHARED_CLIENT_BUILD_H
