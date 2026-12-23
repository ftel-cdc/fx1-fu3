/**
 * @file    acc_report.c
 * @brief   ETH_ACCEPTANCE: console text, check records and the final report.
 * @details The report repeats every check ordered by item, then the five rows of the "Target Specification
 *          2026" table with their result, so that one terminal screen holds the whole acceptance.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "eth_acceptance.h"
#include <stdarg.h>
#include <stddef.h>

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define ACC_CHECKS_MAX 40U
#define ACC_MEASURED_BYTES 72U
#define ACC_NAME_COLUMN 38U
#define ACC_MEASURED_COLUMN 68U
#define ACC_REPORT_COLUMNS 120U

#if defined(CONFIG_ETH_ACC_COLOR) && CONFIG_ETH_ACC_COLOR
#define ACC_COLOR_GREEN "\033[1;32m"
#define ACC_COLOR_RED "\033[1;31m"
#define ACC_COLOR_YELLOW "\033[1;33m"
#define ACC_COLOR_BOLD "\033[1m"
#define ACC_COLOR_OFF "\033[0m"
#else
#define ACC_COLOR_GREEN ""
#define ACC_COLOR_RED ""
#define ACC_COLOR_YELLOW ""
#define ACC_COLOR_BOLD ""
#define ACC_COLOR_OFF ""
#endif

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct {
    const char *id;
    const char *name;
    acc_result_t result;
    char measured[ACC_MEASURED_BYTES];
} acc_check_t;

typedef struct {
    const char *category;
    const char *requirement;
    const char *target;
} acc_item_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static acc_check_t checks[ACC_CHECKS_MAX];
static uint32_t check_count;

/* Rows of the specification table (shortened). */
static const acc_item_t items[ACC_ITEMS] = {
    {"Compliance", "Ethernet MAC Standard", "IEEE 802.3-2022 MAC, 100BASE, frame, CRC/FCS, MAC addr, IPG, FD"},
    {"Compliance", "PHY Interface", "IEEE 802.3-2022 MII + RMII v1.2, 100 Mbps"},
    {"Compliance", "PHY Management Interface", "MDIO/MDC: PHY config, link, auto-negotiation, registers"},
    {"Interface", "Host / Packet Interface", "APB for registers, AXI4-Stream for TX/RX packets"},
    {"Feature", "Operation Mode", "100 Mbps FD TX/RX, CRC, filtering, error handling, MAC addr"},
};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void report_vformat(char *text, uint32_t size_bytes, const char *format, va_list arguments);
static uint32_t report_number(char *digits, uint32_t value, uint32_t base);
static void report_column(const char *text, uint32_t width);
static void report_line(char mark);
static void report_result(acc_result_t result);
static void report_check(const acc_check_t *check);
static uint32_t report_count(uint32_t item, acc_result_t result);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc acc_format */
void acc_format(char *text, uint32_t size_bytes, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    report_vformat(text, size_bytes, format, arguments);
    va_end(arguments);
}

/** @copydoc acc_phase */
void acc_phase(const char *text) {
    fx1_puts("\n>> ");
    fx1_puts(text);
    fx1_putc('\n');
}

/** @copydoc acc_record */
void acc_record(const char *id, const char *name, acc_result_t result, const char *format, ...) {
    if (check_count >= ACC_CHECKS_MAX) {
        fx1_fail(0xE001U);
    }
    acc_check_t *check = &checks[check_count++];
    check->id = id;
    check->name = name;
    check->result = result;
    va_list arguments;
    va_start(arguments, format);
    report_vformat(check->measured, ACC_MEASURED_BYTES, format, arguments);
    va_end(arguments);
    report_check(check);
}

/** @copydoc acc_report_print */
uint32_t acc_report_print(void) {
    uint32_t total[4] = {0U, 0U, 0U, 0U};
    fx1_puts("\n\n");
    report_line('=');
    fx1_puts(ACC_COLOR_BOLD " FTEL ETHERNET MAC IP - ACCEPTANCE REPORT" ACC_COLOR_OFF
                            "      Target Specification 2026      FX1 on FPGA, build " __DATE__ "\n");
    report_line('=');
    for (uint32_t item = 0U; item < ACC_ITEMS; ++item) {
        fx1_puts(ACC_COLOR_BOLD);
        fx1_putdec(item + 1U);
        fx1_puts("   ");
        fx1_puts(items[item].requirement);
        fx1_puts(ACC_COLOR_OFF ": ");
        fx1_puts(items[item].target);
        fx1_putc('\n');
        /* Checks run in the order the hardware needs; print them by number. */
        for (char number = '1'; number <= '9'; ++number) {
            for (uint32_t i = 0U; i < check_count; ++i) {
                if (checks[i].id[0] == (char)('1' + item) && checks[i].id[2] == number) {
                    report_check(&checks[i]);
                }
            }
        }
    }
    report_line('=');
    fx1_puts(" No. ");
    report_column("Category", 12U);
    report_column("Requirement item", 27U);
    report_column("Pass", 7U);
    report_column("Result", 20U);
    fx1_putc('\n');
    report_line('-');
    for (uint32_t item = 0U; item < ACC_ITEMS; ++item) {
        const uint32_t passed = report_count(item, ACC_PASS);
        const uint32_t failed = report_count(item, ACC_FAIL);
        const uint32_t deviations = report_count(item, ACC_DEVIATION);
        const uint32_t missing = report_count(item, ACC_NOT_RUN);
        total[ACC_PASS] += passed;
        total[ACC_FAIL] += failed;
        total[ACC_DEVIATION] += deviations;
        total[ACC_NOT_RUN] += missing;
        char text[16];
        acc_format(text, sizeof(text), "  %u  ", item + 1U);
        fx1_puts(text);
        report_column(items[item].category, 12U);
        report_column(items[item].requirement, 27U);
        acc_format(text, sizeof(text), "%u/%u", passed, passed + failed + missing);
        report_column(text, 7U);
        if (failed != 0U) {
            report_result(ACC_FAIL);
        } else if (missing != 0U) {
            report_result(ACC_NOT_RUN);
            fx1_puts(" (incomplete)");
        } else {
            report_result(ACC_PASS);
        }
        if (deviations != 0U) {
            acc_format(text, sizeof(text), "  + %u ", deviations);
            fx1_puts(text);
            fx1_puts(ACC_COLOR_YELLOW "DEVIATION" ACC_COLOR_OFF " from the specification text");
        }
        fx1_putc('\n');
    }
    report_line('-');
    char summary[112];
    acc_format(summary, sizeof(summary), " OVERALL  %u checks: %u passed, %u failed, %u not run, %u deviations  ->  ",
               check_count, total[ACC_PASS], total[ACC_FAIL], total[ACC_NOT_RUN], total[ACC_DEVIATION]);
    fx1_puts(summary);
    if (total[ACC_FAIL] != 0U) {
        fx1_puts(ACC_COLOR_RED "NOT ACCEPTED" ACC_COLOR_OFF "\n");
    } else if (total[ACC_NOT_RUN] != 0U) {
        fx1_puts(ACC_COLOR_YELLOW "INCOMPLETE" ACC_COLOR_OFF "\n");
    } else if (total[ACC_DEVIATION] != 0U) {
        fx1_puts(ACC_COLOR_GREEN "FUNCTION PASS" ACC_COLOR_OFF ", deviations to sign off\n");
    } else {
        fx1_puts(ACC_COLOR_GREEN "PASS" ACC_COLOR_OFF "\n");
    }
    report_line('=');
    return total[ACC_FAIL] + total[ACC_NOT_RUN];
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static void report_vformat(char *text, uint32_t size_bytes, const char *format, va_list arguments) {
    uint32_t length = 0U;
    char digits[33];
    while (*format != '\0') {
        const char *piece = digits;
        if (*format != '%') {
            digits[0] = *format++;
            digits[1] = '\0';
        } else {
            uint32_t width = 0U;
            ++format;
            while (*format >= '0' && *format <= '9') {
                width = width * 10U + (uint32_t)(*format++ - '0');
            }
            const char conversion = *format++;
            if (conversion == 's') {
                piece = va_arg(arguments, const char *);
            } else {
                char number[33];
                uint32_t count = report_number(number, va_arg(arguments, uint32_t), conversion == 'x' ? 16U : 10U);
                uint32_t at = 0U;
                for (; at + count < width && at < 32U; ++at) {
                    digits[at] = '0';
                }
                while (count > 0U) {
                    digits[at++] = number[--count];
                }
                digits[at] = '\0';
            }
        }
        while (*piece != '\0' && length + 1U < size_bytes) {
            text[length++] = *piece++;
        }
    }
    text[length] = '\0';
}

/* Digits of a value, lowest first. */
static uint32_t report_number(char *digits, uint32_t value, uint32_t base) {
    uint32_t count = 0U;
    do {
        digits[count++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value != 0U);
    return count;
}

static void report_column(const char *text, uint32_t width) {
    uint32_t length = 0U;
    while (text[length] != '\0') {
        fx1_putc(text[length++]);
    }
    for (; length < width; ++length) {
        fx1_putc(' ');
    }
}

static void report_line(char mark) {
    for (uint32_t i = 0U; i < ACC_REPORT_COLUMNS; ++i) {
        fx1_putc(mark);
    }
    fx1_putc('\n');
}

static void report_result(acc_result_t result) {
    switch (result) {
        case ACC_PASS:
            fx1_puts(ACC_COLOR_GREEN "PASS" ACC_COLOR_OFF);
            break;
        case ACC_FAIL:
            fx1_puts(ACC_COLOR_RED "FAIL" ACC_COLOR_OFF);
            break;
        case ACC_DEVIATION:
            fx1_puts(ACC_COLOR_YELLOW "DEVIATION" ACC_COLOR_OFF);
            break;
        default:
            fx1_puts(ACC_COLOR_YELLOW "NOT RUN" ACC_COLOR_OFF);
            break;
    }
}

static void report_check(const acc_check_t *check) {
    fx1_putc(' ');
    report_column(check->id, 5U);
    report_column(check->name, ACC_NAME_COLUMN);
    report_column(check->measured, ACC_MEASURED_COLUMN);
    report_result(check->result);
    fx1_putc('\n');
}

static uint32_t report_count(uint32_t item, acc_result_t result) {
    uint32_t count = 0U;
    for (uint32_t i = 0U; i < check_count; ++i) {
        if (checks[i].id[0] == (char)('1' + item) && checks[i].result == result) {
            ++count;
        }
    }
    return count;
}
