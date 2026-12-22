#pragma once

#include <libskale/httpserveroverride.h>
#include <libweb3jsonrpc/Eth.h>

/// Serves the most used eth_ methods from Boost.JSON requests, without the jsoncpp server
void inject_fast_rpc_handlers( SkaleServerOverride::opts_t& serverOpts, dev::rpc::Eth* pEthFace );
