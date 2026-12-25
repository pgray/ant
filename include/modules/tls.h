#pragma once

#include "types.h"

typedef struct ant_tls_context_wrap_s ant_tls_context_wrap_t;
struct tls_context_s;

__attribute__((cold, minsize)) 
ant_value_t tls_library(ant_t *js);
void tls_init_socket_proto(ant_t *js);
void cleanup_tls_module(ant_t *js);
ant_value_t js_tls_check_server_identity(ant_params_t);

// keeps a SecureContext usable even if it is closed, NULL if the value is not an open one
ant_tls_context_wrap_t *Ant_TlsContext_Retain(ant_value_t value);
void Ant_TlsContext_Release(ant_tls_context_wrap_t *wrap);
struct tls_context_s *Ant_TlsContext_Get(ant_tls_context_wrap_t *wrap);
