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
/// @file
/// Tests for the ML-DSA verification wrapper; vectors are described in mldsa_vectors/README.md.

#include <test/tools/libtesteth/MlDsaTestHelper.h>
#include <test/tools/libtesteth/TestHelper.h>
#include <boost/test/unit_test.hpp>

#include <array>

using namespace std;
using namespace dev;
using namespace dev::crypto;
using namespace dev::test;

namespace {

constexpr std::array c_allParams = { MlDsaParams::MlDsa44, MlDsaParams::MlDsa65,
    MlDsaParams::MlDsa87 };

bool verify( MlDsaParams _params, MlDsaSignedMessage const& _m ) {
    return mlDsaVerify( _params, ref( _m.publicKey ), ref( _m.message ), ref( _m.signature ) );
}

MlDsaParams paramsOf( string const& _name ) {
    if ( _name == "ML-DSA-44" )
        return MlDsaParams::MlDsa44;
    if ( _name == "ML-DSA-65" )
        return MlDsaParams::MlDsa65;
    BOOST_REQUIRE_EQUAL( _name, "ML-DSA-87" );
    return MlDsaParams::MlDsa87;
}

void checkWycheproof( string const& _file ) {
    auto const vectors = mlDsaLoadVectors( _file );
    MlDsaParams const params = paramsOf( vectors["algorithm"] );
    size_t valid = 0, invalid = 0;
    for ( auto const& group : vectors["testGroups"] ) {
        bytes const publicKey = fromHex( group["publicKey"].get< string >() );
        for ( auto const& test : group["tests"] ) {
            bool const expected = test["result"] == "valid";
            bytes const message = fromHex( test["msg"].get< string >() );
            bytes const signature = fromHex( test["sig"].get< string >() );
            BOOST_CHECK_MESSAGE( mlDsaVerify( params, ref( publicKey ), ref( message ),
                                     ref( signature ) ) == expected,
                _file << " tcId " << test["tcId"] << ": " << test["comment"] );
            ++( expected ? valid : invalid );
        }
    }
    BOOST_REQUIRE_GT( valid, 0 );
    BOOST_REQUIRE_GT( invalid, 0 );
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE( MlDsaTests, TestOutputHelperFixture )

BOOST_AUTO_TEST_CASE( sizes ) {
    BOOST_REQUIRE_EQUAL( mlDsaPublicKeySize( MlDsaParams::MlDsa44 ), 1312 );
    BOOST_REQUIRE_EQUAL( mlDsaPublicKeySize( MlDsaParams::MlDsa65 ), 1952 );
    BOOST_REQUIRE_EQUAL( mlDsaPublicKeySize( MlDsaParams::MlDsa87 ), 2592 );
    BOOST_REQUIRE_EQUAL( mlDsaSignatureSize( MlDsaParams::MlDsa44 ), 2420 );
    BOOST_REQUIRE_EQUAL( mlDsaSignatureSize( MlDsaParams::MlDsa65 ), 3309 );
    BOOST_REQUIRE_EQUAL( mlDsaSignatureSize( MlDsaParams::MlDsa87 ), 4627 );
}

BOOST_AUTO_TEST_CASE( wycheproof44 ) {
    checkWycheproof( "wycheproof_mldsa_44_verify_empty_context.json" );
}

BOOST_AUTO_TEST_CASE( wycheproof65 ) {
    checkWycheproof( "wycheproof_mldsa_65_verify_empty_context.json" );
}

BOOST_AUTO_TEST_CASE( wycheproof87 ) {
    checkWycheproof( "wycheproof_mldsa_87_verify_empty_context.json" );
}

BOOST_AUTO_TEST_CASE( acvpSigVer ) {
    auto const vectors = mlDsaLoadVectors( "acvp_mldsa_sigver_pure_empty_context.json" );
    BOOST_REQUIRE_EQUAL( vectors["tests"].size(), 4 );
    for ( auto const& test : vectors["tests"] ) {
        bytes const publicKey = fromHex( test["pk"].get< string >() );
        bytes const message = fromHex( test["message"].get< string >() );
        bytes const signature = fromHex( test["signature"].get< string >() );
        BOOST_CHECK_MESSAGE( mlDsaVerify( paramsOf( test["parameterSet"] ), ref( publicKey ),
                                 ref( message ), ref( signature ) ) == test["testPassed"],
            "tcId " << test["tcId"] );
    }
}

BOOST_AUTO_TEST_CASE( signThenVerify ) {
    for ( auto params : c_allParams )
        for ( size_t size : { 0, 32, 10000 } ) {
            bytes message( size );
            for ( size_t i = 0; i < size; ++i )
                message[i] = static_cast< uint8_t >( i * 7 );
            BOOST_REQUIRE( verify( params, mlDsaSign( params, message ) ) );
        }
}

BOOST_AUTO_TEST_CASE( flippedBits ) {
    for ( auto params : c_allParams ) {
        MlDsaSignedMessage const original = mlDsaSign( params, bytes( 32, 0x5a ) );
        for ( auto field : { &MlDsaSignedMessage::publicKey, &MlDsaSignedMessage::message,
                  &MlDsaSignedMessage::signature } )
            for ( size_t position : { size_t( 0 ), ( original.*field ).size() - 1 } ) {
                MlDsaSignedMessage changed = original;
                ( changed.*field )[position] ^= 0x01;
                BOOST_CHECK( !verify( params, changed ) );
            }
    }
}

BOOST_AUTO_TEST_CASE( wrongLengths ) {
    for ( auto params : c_allParams ) {
        MlDsaSignedMessage const original = mlDsaSign( params, bytes( 32, 0x5a ) );
        for ( auto field : { &MlDsaSignedMessage::publicKey, &MlDsaSignedMessage::signature } ) {
            MlDsaSignedMessage truncated = original;
            ( truncated.*field ).pop_back();
            BOOST_CHECK( !verify( params, truncated ) );

            MlDsaSignedMessage extended = original;
            ( extended.*field ).push_back( 0 );
            BOOST_CHECK( !verify( params, extended ) );

            MlDsaSignedMessage empty = original;
            ( empty.*field ).clear();
            BOOST_CHECK( !verify( params, empty ) );
        }
    }
}

BOOST_AUTO_TEST_CASE( otherParameterSet ) {
    MlDsaSignedMessage const signed44 = mlDsaSign( MlDsaParams::MlDsa44, bytes( 32, 0x5a ) );
    BOOST_CHECK( !verify( MlDsaParams::MlDsa65, signed44 ) );
    BOOST_CHECK( !verify( MlDsaParams::MlDsa87, signed44 ) );
}

BOOST_AUTO_TEST_CASE( allZeros ) {
    for ( auto params : c_allParams ) {
        MlDsaSignedMessage const zeros{ bytes( mlDsaPublicKeySize( params ) ), bytes( 32 ),
            bytes( mlDsaSignatureSize( params ) ) };
        BOOST_CHECK( !verify( params, zeros ) );
    }
}

BOOST_AUTO_TEST_SUITE_END()
