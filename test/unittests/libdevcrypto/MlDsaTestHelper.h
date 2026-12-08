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
MlDsaSignedMessage mldsaSign( crypto::MlDsaParams _params, bytes const& _message );

nlohmann::json mldsaLoadVectors( std::string const& _fileName );

/// The Wycheproof "baseline" valid case (tcId 1), made by an independent implementation.
MlDsaSignedMessage mldsaWycheproofBaseline( crypto::MlDsaParams _params );

}  // namespace test
}  // namespace dev
