#ifndef ANT_ASAN_OPTIONS_H
#define ANT_ASAN_OPTIONS_H

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
// Ant leaves its heap to process exit, and the collector scans the native
// stack, which must not move to ASan's fake frames. ASAN_OPTIONS overrides both.
__attribute__((used, visibility("default"))) const char *__asan_default_options(void) {
  return "detect_leaks=0:detect_stack_use_after_return=0";
}
#endif
#endif

#endif
