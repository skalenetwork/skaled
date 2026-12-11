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

#include "MlDsaTestHelper.h"

#include <mldsa_native_all.h>

#include <boost/test/unit_test.hpp>

#include <array>
#include <cstdlib>
#include <fstream>

using namespace dev::crypto;

namespace {

struct MlDsaSigner {
    size_t secretKeySize;
    decltype( &skaled_mldsa44_keypair_internal ) keypair;
    decltype( &skaled_mldsa44_signature_internal ) sign;
    const char* wycheproofFile;
};

MlDsaSigner const& signerFor( MlDsaParams _params ) {
    static const std::array signers = {
        MlDsaSigner{ MLDSA44_SECRETKEYBYTES, skaled_mldsa44_keypair_internal,
            skaled_mldsa44_signature_internal, "wycheproof_mldsa_44_verify_empty_context.json" },
        MlDsaSigner{ MLDSA65_SECRETKEYBYTES, skaled_mldsa65_keypair_internal,
            skaled_mldsa65_signature_internal, "wycheproof_mldsa_65_verify_empty_context.json" },
        MlDsaSigner{ MLDSA87_SECRETKEYBYTES, skaled_mldsa87_keypair_internal,
            skaled_mldsa87_signature_internal, "wycheproof_mldsa_87_verify_empty_context.json" },
    };
    return signers[static_cast< size_t >( _params )];
}

}  // namespace

// Pure ML-DSA with an empty context signs M' = 0x00 || 0x00 || M (FIPS 204, Algorithm 2).
dev::test::MlDsaSignedMessage dev::test::mlDsaSign( MlDsaParams _params, bytes const& _message ) {
    MlDsaSigner const& signer = signerFor( _params );
    MlDsaSignedMessage result{ bytes( mlDsaPublicKeySize( _params ) ), _message,
        bytes( mlDsaSignatureSize( _params ) ) };
    bytes secretKey( signer.secretKeySize );
    bytes const seed( MLDSA_SEEDBYTES, 0x11 );
    bytes const rnd( MLDSA_RNDBYTES, 0x22 );
    bytes const prefix{ 0x00, 0x00 };
    BOOST_REQUIRE_EQUAL(
        signer.keypair( result.publicKey.data(), secretKey.data(), seed.data() ), 0 );
    BOOST_REQUIRE_EQUAL( signer.sign( result.signature.data(), _message.data(), _message.size(),
                             prefix.data(), prefix.size(), rnd.data(), secretKey.data(), 0 ),
        0 );
    return result;
}

nlohmann::json dev::test::mlDsaLoadVectors( std::string const& _fileName ) {
    // The compiled-in directory is the source tree testeth was built from; the environment
    // variable of the same name lets the binary run from another checkout.
    char const* const overrideDir = std::getenv( "MLDSA_VECTORS_DIR" );
    std::string const path =
        std::string( overrideDir && *overrideDir ? overrideDir : MLDSA_VECTORS_DIR ) + "/" +
        _fileName;
    std::ifstream file( path );
    BOOST_REQUIRE_MESSAGE(
        file, "cannot open " << path << "; set MLDSA_VECTORS_DIR to the vectors directory" );
    return nlohmann::json::parse( file );
}

dev::test::MlDsaSignedMessage dev::test::mlDsaWycheproofBaseline( MlDsaParams _params ) {
    auto const vectors = mlDsaLoadVectors( signerFor( _params ).wycheproofFile );
    auto const& group = vectors["testGroups"][0];
    auto const& test = group["tests"][0];
    BOOST_REQUIRE_EQUAL( test["tcId"], 1 );
    BOOST_REQUIRE_EQUAL( test["result"], "valid" );
    return { fromHex( group["publicKey"].get< std::string >() ),
        fromHex( test["msg"].get< std::string >() ), fromHex( test["sig"].get< std::string >() ) };
}
