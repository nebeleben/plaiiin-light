#pragma once

#include "esp_http_server.h"

// Registers a handler like httpd_register_uri_handler(), timed: the slowest
// request since boot shows in GET /api/health (see http_slowest.h). Every
// handler of the lamp's web server is registered with this.
esp_err_t http_timed_register(httpd_handle_t server, const httpd_uri_t *uri);
