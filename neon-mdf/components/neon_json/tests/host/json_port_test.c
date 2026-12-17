/* Host check of neon_json's port (NEON_JSON_PORT_HOST): cJSON.c compiled with port/neon_json_port.h, so every
 * cJSON call goes through the port's heap, number formatter/parser, tolower and strcpy; results compared with the
 * C library. Run: ./run_host_test.sh */
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

double neon_json_port_strtod(const char *text, char **end);
int neon_json_port_sprintf(char *buffer, const char *format, ...);

static int failures;
static int checks;

static void expect(int ok, const char *what) {
    ++checks;
    if (!ok) {
        ++failures;
        printf("FAIL: %s\n", what);
    }
}

static void roundtrip(const char *in, const char *want) {
    cJSON *root = cJSON_Parse(in);
    char *out = root != NULL ? cJSON_PrintUnformatted(root) : NULL;
    char what[512];
    snprintf(what, sizeof(what), "roundtrip %s -> %s (got %s)", in, want, out != NULL ? out : "(null)");
    expect(out != NULL && strcmp(out, want) == 0, what);
    cJSON_free(out);
    cJSON_Delete(root);
}

static void number(const char *text) {
    char *end_port = NULL;
    char *end_libc = NULL;
    const double port = neon_json_port_strtod(text, &end_port);
    const double libc = strtod(text, &end_libc);
    char what[256];
    const double scale = fabs(libc) > 1.0 ? fabs(libc) : 1.0;
    snprintf(what, sizeof(what), "strtod %s: port %.17g libc %.17g", text, port, libc);
    expect(end_port == end_libc && fabs(port - libc) <= scale * 1e-14, what);
}

static void format_g(double value, int precision) {
    char port[64];
    char libc[64];
    char format[16];
    snprintf(format, sizeof(format), "%%1.%dg", precision);
    neon_json_port_sprintf(port, format, value);
    snprintf(libc, sizeof(libc), format, value);
    const double back = strtod(port, NULL);
    const double scale = fabs(value) > 0.0 ? fabs(value) : 1.0;
    char what[256];
    snprintf(what, sizeof(what), "%%g %.17g p%d: port '%s' libc '%s'", value, precision, port, libc);
    expect(fabs(back - value) <= scale * 1e-13 && strlen(port) < 26U, what);
}

int main(void) {
    roundtrip("{\"Method\":\"SET\",\"MessageType\":\"OwnerStatus\",\"Data\":{\"Status\":true},\"Timestamp\":1797400000}",
              "{\"Method\":\"SET\",\"MessageType\":\"OwnerStatus\",\"Data\":{\"Status\":true},\"Timestamp\":1797400000}");
    roundtrip("{\"Sdp\":\"v=0\\r\\no=- 1 1 IN IP4 0.0.0.0\\r\\n\",\"x\":\"\\u00e9\\\"q\\\\\"}",
              "{\"Sdp\":\"v=0\\r\\no=- 1 1 IN IP4 0.0.0.0\\r\\n\",\"x\":\"\xc3\xa9\\\"q\\\\\"}");
    roundtrip("[0,-1,2147483647,-2147483648,1.5,-0.25,1e-7,3.14159]", "[0,-1,2147483647,-2147483648,1.5,-0.25,1e-07,3.14159]");
    roundtrip("{\"a\":[],\"b\":{},\"c\":null,\"d\":false,\"e\":\"\"}", "{\"a\":[],\"b\":{},\"c\":null,\"d\":false,\"e\":\"\"}");
    roundtrip("{\"ctrl\":\"\\u0001\\t\"}", "{\"ctrl\":\"\\u0001\\t\"}");

    /* case-insensitive lookup (tolower), which protocol code may rely on */
    cJSON *root = cJSON_Parse("{\"ClientId\":\"viewer-01\"}");
    expect(root != NULL && cJSON_GetObjectItem(root, "clientid") != NULL, "case-insensitive GetObjectItem");
    expect(root != NULL && cJSON_GetObjectItemCaseSensitive(root, "clientid") == NULL, "case-sensitive lookup");
    cJSON_Delete(root);

    /* nesting limit (CJSON_NESTING_LIMIT=16) */
    char deep[64];
    memset(deep, '[', 17);
    memset(deep + 17, ']', 17);
    deep[34] = '\0';
    expect(cJSON_Parse(deep) == NULL, "17 levels refused");
    deep[16] = ']';
    deep[33] = '\0';
    memset(deep, '[', 16);
    memset(deep + 16, ']', 16);
    deep[32] = '\0';
    cJSON *ok = cJSON_Parse(deep);
    expect(ok != NULL, "16 levels accepted");
    cJSON_Delete(ok);

    /* building and printing (print buffer growth goes through realloc of the port) */
    cJSON *big = cJSON_CreateObject();
    char key[16];
    for (int i = 0; i < 300; ++i) {
        snprintf(key, sizeof(key), "k%d", i);
        cJSON_AddNumberToObject(big, key, i * 1000003);
    }
    char *printed = cJSON_Print(big);
    expect(printed != NULL && strstr(printed, "\"k299\":\t299000897") != NULL, "large print");
    cJSON_free(printed);
    cJSON_Delete(big);

    const char *numbers[] = {"0", "-0", "7", "-12", "1797400000", "4294967295", "18446744073709551615",
                             "123456789012345678901234", "1.5", "-0.25", "3.14159", "0.1", "1e10", "1E-7",
                             "2.5e+3", "-6.02214076e23", "1e308", "4.9e-324", "0.000000123", "12.", "abc"};
    for (size_t i = 0; i < sizeof(numbers) / sizeof(numbers[0]); ++i) {
        number(numbers[i]);
    }
    const double values[] = {1.5, -0.25, 3.14159, 0.1, 1e10, 1e-7, 2500.0, -6.02214076e23, 123456.789, 1e21,
                             9.999999999999999e22, 0.000123, 100.0, 1.0 / 3.0};
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        format_g(values[i], 15);
        format_g(values[i], 17);
    }
    char buf[64];
    neon_json_port_sprintf(buf, "u%04x", 0x1fU);
    expect(strcmp(buf, "u001f") == 0, "u%04x");
    neon_json_port_sprintf(buf, "%i.%i.%i", 1, 7, 19);
    expect(strcmp(buf, "1.7.19") == 0, "%i.%i.%i");
    expect(strcmp(cJSON_Version(), "1.7.19") == 0, "cJSON_Version");

    printf("neon_json port host test: %d/%d PASS\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
