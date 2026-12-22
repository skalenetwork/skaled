/* Public API of all three ML-DSA parameter sets, as in examples/monolithic_build_multilevel. */
#ifndef SKALED_MLDSA_NATIVE_ALL_H
#define SKALED_MLDSA_NATIVE_ALL_H

#include "mldsa_native_options.h"

#define MLD_CONFIG_PARAMETER_SET 44
#include "mldsa_native.h"
#undef MLD_CONFIG_PARAMETER_SET
#undef MLD_H

#define MLD_CONFIG_PARAMETER_SET 65
#include "mldsa_native.h"
#undef MLD_CONFIG_PARAMETER_SET
#undef MLD_H

#define MLD_CONFIG_PARAMETER_SET 87
#include "mldsa_native.h"
#undef MLD_CONFIG_PARAMETER_SET
#undef MLD_H

#endif
