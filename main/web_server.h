#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Start the HTTP server (port 80): GET / status + upload page,
// POST /upload streams the raw GIF body into the "gifdata" flash partition.
void web_server_start(void);

#ifdef __cplusplus
}
#endif