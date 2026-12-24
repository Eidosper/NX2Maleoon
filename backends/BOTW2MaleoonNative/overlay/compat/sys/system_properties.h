// OHOS shim for Android's <sys/system_properties.h>: no Android property service here; lookups return 0 (empty).
#pragma once
#define PROP_VALUE_MAX 92
#ifdef __cplusplus
extern "C" {
#endif
int __system_property_get(const char *name, char *value);
#ifdef __cplusplus
}
#endif
