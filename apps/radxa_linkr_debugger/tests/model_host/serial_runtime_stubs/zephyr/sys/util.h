#ifndef LINKR_DEBUGGER_SERIAL_RUNTIME_STUB_UTIL_H_
#define LINKR_DEBUGGER_SERIAL_RUNTIME_STUB_UTIL_H_

#define BIT(n) (1UL << (n))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
/* Exercise the optional listener, including full-size atomic UART TX. */
#define TEST_CONFIG_LINKR_DEBUGGER_RAW_TCP 1
#define TEST_CONFIG_THREAD_NAME 0
#define IS_ENABLED(option) TEST_##option
#define ARG_UNUSED(arg) ((void)(arg))
#define BUILD_ASSERT(condition, message) _Static_assert(condition, message)

#endif
