/*
    Copyright (C) 2026 SKALE Labs

    This file is part of skaled.

    skaled is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    skaled is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with skaled.  If not, see <http://www.gnu.org/licenses/>.
*/
/** @file MlDsa.cpp
 */

#include "MlDsa.h"

#include <mldsa_native_all.h>

#include <array>

namespace dev {
namespace crypto {

namespace {

struct MlDsaScheme {
    size_t publicKeySize;
    size_t signatureSize;
    decltype( &skaled_mldsa44_verify ) verify;
};

constexpr std::array c_schemes = {
    MlDsaScheme{ MLDSA44_PUBLICKEYBYTES, MLDSA44_BYTES, skaled_mldsa44_verify },
    MlDsaScheme{ MLDSA65_PUBLICKEYBYTES, MLDSA65_BYTES, skaled_mldsa65_verify },
    MlDsaScheme{ MLDSA87_PUBLICKEYBYTES, MLDSA87_BYTES, skaled_mldsa87_verify },
};

MlDsaScheme const& schemeOf( MlDsaParams _params ) {
    return c_schemes[static_cast< size_t >( _params )];
}

}  // namespace

size_t mlDsaPublicKeySize( MlDsaParams _params ) {
    return schemeOf( _params ).publicKeySize;
}

size_t mlDsaSignatureSize( MlDsaParams _params ) {
    return schemeOf( _params ).signatureSize;
}

bool mlDsaVerify( MlDsaParams _params, bytesConstRef _publicKey, bytesConstRef _message,
    bytesConstRef _signature ) noexcept {
    MlDsaScheme const& scheme = schemeOf( _params );
    if ( _publicKey.size() != scheme.publicKeySize || _signature.size() != scheme.signatureSize )
        return false;
    return scheme.verify( _signature.data(), _message.data(), _message.size(), nullptr, 0,
               _publicKey.data() ) == 0;
}

}  // namespace crypto
}  // namespace dev
