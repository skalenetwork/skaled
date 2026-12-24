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

size_t mlDsaPublicKeySize( MlDsaParams _params );
size_t mlDsaSignatureSize( MlDsaParams _params );

/// Pure ML-DSA.Verify with an empty context; false for wrong sizes or malformed input.
[[nodiscard]] bool mlDsaVerify( MlDsaParams _params, bytesConstRef _publicKey,
    bytesConstRef _message, bytesConstRef _signature ) noexcept;

}  // namespace crypto
}  // namespace dev
