#pragma once

#include <stdbool.h>

/* Embedded settings page at http://<device-ip>/config.  The same page is
 * available at http://192.168.4.1/ through the MRRC-Watch-XXXX onboarding AP. */
void web_config_start(void);
void web_config_portal(void);
bool web_config_portal_requested(void);
void web_config_clear_portal_request(void);
bool web_config_running(void);
int  web_config_last_err(void);
