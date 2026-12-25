#pragma once

#include <tlsuv/tls_engine.h>
#include "types.h"

// the object of tls.TLSSocket.prototype.getPeerCertificate(), empty without a peer certificate
ant_value_t Ant_TlsPeer_Certificate(ant_t *js, tlsuv_engine_t engine, bool detailed);

// checks the chain, then calls check_identity (the default check if it is undefined) for the host name
// returns undefined, or the reason why the peer is not trusted
ant_value_t Ant_TlsPeer_Verify(ant_t *js, tlsuv_engine_t engine, const char *hostname, ant_value_t check_identity);
