/**
 * Data URI Protocol Handler
 *
 * Handles loading modules from data: URIs.
 * Supports:
 *   - data:text/javascript,...
 *   - data:text/javascript;base64,...
 *   - data:application/javascript,...
 *   - data:application/javascript;base64,...
 */

#ifndef __JSRT_MODULE_DATA_HANDLER_H__
#define __JSRT_MODULE_DATA_HANDLER_H__

#include "../../util/file.h"

/**
 * Initialize data URI protocol handler
 *
 * Registers the data: protocol handler with the protocol registry.
 * Must be called after jsrt_init_protocol_handlers().
 */
void jsrt_data_handler_init(void);

/**
 * Cleanup data URI protocol handler
 */
void jsrt_data_handler_cleanup(void);

/**
 * Load function for data: URIs
 *
 * Parses data: URIs and returns the decoded content.
 *
 * @param url Full data: URI
 * @param user_data Custom data (unused)
 * @return JSRT_ReadFileResult with decoded content or error
 */
JSRT_ReadFileResult jsrt_data_handler_load(const char* url, void* user_data);

#endif  // __JSRT_MODULE_DATA_HANDLER_H__
