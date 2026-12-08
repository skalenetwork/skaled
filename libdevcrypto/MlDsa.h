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
/** @file MlDsa.h
 * ML-DSA (FIPS 204) signature verification.
 */

#pragma once

#include <libdevcore/Common.h>

namespace dev {
namespace crypto {

enum class MlDsaParams { MlDsa44, MlDsa65, MlDsa87 };

constexpr size_t mldsaPublicKeySize( MlDsaParams _params ) {
    switch ( _params ) {
    case MlDsaParams::MlDsa44:
        return 1312;
    case MlDsaParams::MlDsa65:
        return 1952;
    case MlDsaParams::MlDsa87:
        return 2592;
    }
    return 0;
}

constexpr size_t mldsaSignatureSize( MlDsaParams _params ) {
    switch ( _params ) {
    case MlDsaParams::MlDsa44:
        return 2420;
    case MlDsaParams::MlDsa65:
        return 3309;
    case MlDsaParams::MlDsa87:
        return 4627;
    }
    return 0;
}

/// Pure ML-DSA.Verify with an empty context; false for wrong sizes or malformed input. No throw.
bool mldsaVerify( MlDsaParams _params, bytesConstRef _publicKey, bytesConstRef _message,
    bytesConstRef _signature );

}  // namespace crypto
}  // namespace dev
