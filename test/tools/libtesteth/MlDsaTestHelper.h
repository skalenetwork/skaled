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

#pragma once

#include <libdevcore/CommonData.h>
#include <libdevcrypto/MlDsa.h>

#include <json.hpp>

namespace dev {
namespace test {

struct MlDsaSignedMessage {
    bytes publicKey;
    bytes message;
    bytes signature;

    /// Precompiled input: public key, then signature, then message.
    bytes precompiledInput() const { return publicKey + signature + message; }
};

/// Signs with the library's own signer, pure ML-DSA, empty context, fixed seeds.
MlDsaSignedMessage mlDsaSign( crypto::MlDsaParams _params, bytes const& _message );

nlohmann::json mlDsaLoadVectors( std::string const& _fileName );

/// The Wycheproof "baseline" valid case (tcId 1), made by an independent implementation.
MlDsaSignedMessage mlDsaWycheproofBaseline( crypto::MlDsaParams _params );

}  // namespace test
}  // namespace dev
