/**
 * @file    neon_json.h
 * @brief   Neon JSON: cJSON 1.7.19 (components/neon_json/third_party/cJSON, git submodule, unmodified) on FX1.
 * @details Include this header instead of cJSON.h. The cJSON API is unchanged (cJSON_Parse, cJSON_GetObjectItem,
 *          cJSON_PrintUnformatted, ...). Memory comes from the FreeRTOS heap through the port
 *          (port/neon_json_port.c); a string returned by cJSON_Print* must be released with cJSON_free().
 *          Nesting is limited to NEON_JSON_NESTING_LIMIT levels (cJSON recurses once per level: network input
 *          must not exhaust a task stack). Numbers: integers print exactly; other numbers with up to 17
 *          significant digits (see the port).
 * @note    cJSON is not thread-safe per object; distinct objects may be used from distinct tasks.
 */
#ifndef __NEON_JSON_H__
#define __NEON_JSON_H__

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Deepest nesting cJSON_Parse accepts (CJSON_NESTING_LIMIT of this build). */
#define NEON_JSON_NESTING_LIMIT 16

#ifdef __cplusplus
}
#endif
#endif /* __NEON_JSON_H__ */
