#pragma once

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

// Development-only diagnostics, registered alongside the development file manager.
esp_err_t storage_benchmark_http(httpd_req_t *request);

#ifdef __cplusplus
}
#endif
