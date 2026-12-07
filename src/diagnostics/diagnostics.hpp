#pragma once

#ifdef __cplusplus
void diagnostics_init();
void diagnostics_shutdown();
extern "C"
void diagnostics_log(const char *format, ...) noexcept __attribute__((format(printf, 1, 2)));
#else
void diagnostics_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
#endif
