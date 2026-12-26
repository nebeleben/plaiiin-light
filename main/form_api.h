/* /api/form: read, store, check and remove the lamp's custom form.
 *   GET    /api/form        user   the form, or the render grid as one segment
 *   PUT    /api/form        admin  body = form text, ?setCount=<n> agrees to a new LED count
 *   DELETE /api/form        admin  remove the stored form
 *   POST   /api/form/check  user   parse the text without storing it */
#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

esp_err_t form_api_register(httpd_handle_t server);
