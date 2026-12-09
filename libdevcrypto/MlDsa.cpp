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

namespace dev {
namespace crypto {

static_assert( MLDSA44_PUBLICKEYBYTES == mldsaPublicKeySize( MlDsaParams::MlDsa44 ) );
static_assert( MLDSA65_PUBLICKEYBYTES == mldsaPublicKeySize( MlDsaParams::MlDsa65 ) );
static_assert( MLDSA87_PUBLICKEYBYTES == mldsaPublicKeySize( MlDsaParams::MlDsa87 ) );
static_assert( MLDSA44_BYTES == mldsaSignatureSize( MlDsaParams::MlDsa44 ) );
static_assert( MLDSA65_BYTES == mldsaSignatureSize( MlDsaParams::MlDsa65 ) );
static_assert( MLDSA87_BYTES == mldsaSignatureSize( MlDsaParams::MlDsa87 ) );

bool mldsaVerify( MlDsaParams _params, bytesConstRef _publicKey, bytesConstRef _message,
    bytesConstRef _signature ) noexcept {
    if ( _publicKey.size() != mldsaPublicKeySize( _params ) ||
         _signature.size() != mldsaSignatureSize( _params ) )
        return false;

    switch ( _params ) {
    case MlDsaParams::MlDsa44:
        return skaled_mldsa44_verify( _signature.data(), _message.data(), _message.size(), nullptr,
                   0, _publicKey.data() ) == 0;
    case MlDsaParams::MlDsa65:
        return skaled_mldsa65_verify( _signature.data(), _message.data(), _message.size(), nullptr,
                   0, _publicKey.data() ) == 0;
    case MlDsaParams::MlDsa87:
        return skaled_mldsa87_verify( _signature.data(), _message.data(), _message.size(), nullptr,
                   0, _publicKey.data() ) == 0;
    }
    return false;
}

}  // namespace crypto
}  // namespace dev
