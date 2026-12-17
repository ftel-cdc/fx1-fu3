/**
 * @file    neon_json_port.h
 * @brief   Platform header force-included (-include) into cJSON.c of neon_json, kept unmodified.
 * @details The FX1 image links no C library. cJSON.c calls a few functions of it: heap (malloc, free, realloc),
 *          sprintf/sscanf for numbers, strtod, tolower, strcpy. The C library headers are included first (their
 *          include guards keep cJSON's own #include lines from undoing this), then each name is mapped to a
 *          neon_json_port_* function of neon_json_port.c, so no global C library symbol is defined here.
 */
#ifndef NEON_JSON_PORT_H
#define NEON_JSON_PORT_H

#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *neon_json_port_malloc(size_t size);
void neon_json_port_free(void *pointer);
void *neon_json_port_realloc(void *pointer, size_t size);
int neon_json_port_sprintf(char *buffer, const char *format, ...);
int neon_json_port_sscanf(const char *text, const char *format, ...);
double neon_json_port_strtod(const char *text, char **end);
int neon_json_port_tolower(int c);
char *neon_json_port_strcpy(char *destination, const char *source);

#undef tolower
#define tolower(c) neon_json_port_tolower(c)
#define malloc neon_json_port_malloc
#define free neon_json_port_free
#define realloc neon_json_port_realloc
#define sprintf neon_json_port_sprintf
#define sscanf neon_json_port_sscanf
#define strtod neon_json_port_strtod
#define strcpy neon_json_port_strcpy
/* Sign-bit clear, no libm call (soft-float). */
#define fabs(x) __builtin_fabs(x)

#endif /* NEON_JSON_PORT_H */
