/*
    Copyright (C) 2026-present, SKALE Labs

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

#ifdef BITE

#include <libethereum/patches/BlockTransactionIndexes.h>
#include <test/tools/libtesteth/TestOutputHelper.h>
#include <boost/test/unit_test.hpp>

#include <memory>
#include <vector>

using namespace dev::eth::patches;

namespace {

DecryptedRegularTxFields fields( uint8_t _marker ) {
    DecryptedRegularTxFields result;
    result.data = { _marker };
    result.to.fill( _marker );
    return result;
}

DecryptedCTXArgs args( uint8_t _marker ) {
    DecryptedCTXArgs result;
    result.args = { { _marker } };
    return result;
}

DecryptedTransactions decrypted(
    DecryptedCTXTxsMap _ctxs = DecryptedCTXTxsMap(), DecryptedRegularTxsMap _regular = {} ) {
    return DecryptedTransactions( std::make_shared< DecryptedCTXTxsMap >( std::move( _ctxs ) ),
        std::make_shared< DecryptedRegularTxsMap >( std::move( _regular ) ) );
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE( BlockTransactionIndexesSuite, dev::test::TestOutputHelperFixture )

// every transaction kept: the maps are unchanged
BOOST_AUTO_TEST_CASE( allKept ) {
    auto result = rekeyDecryptedTransactions(
        decrypted( { { 0, args( 1 ) }, { 1, std::nullopt } }, { { 3, fields( 4 ) } } ),
        { 0, 1, 2, 3 } );

    BOOST_REQUIRE_EQUAL( result.ctxTxsMap->size(), 2 );
    BOOST_REQUIRE( result.ctxTxsMap->at( 0 )->args == args( 1 ).args );
    BOOST_REQUIRE( !result.ctxTxsMap->at( 1 ).has_value() );
    BOOST_REQUIRE_EQUAL( result.regularTxsMap->size(), 1 );
    BOOST_REQUIRE( result.regularTxsMap->at( 3 )->data == fields( 4 ).data );
}

// CTX section of 3 where only the first is kept, then regular transactions at 3, 4, 5
BOOST_AUTO_TEST_CASE( ctxSectionCut ) {
    auto result = rekeyDecryptedTransactions(
        decrypted( { { 0, args( 1 ) }, { 1, args( 2 ) }, { 2, std::nullopt } },
            { { 3, fields( 4 ) }, { 5, std::nullopt } } ),
        { 0, 3, 4, 5 } );

    BOOST_REQUIRE_EQUAL( result.ctxTxsMap->size(), 1 );
    BOOST_REQUIRE( result.ctxTxsMap->at( 0 )->args == args( 1 ).args );

    // consensus index 3 is block index 1, consensus index 5 is block index 3
    BOOST_REQUIRE_EQUAL( result.regularTxsMap->size(), 2 );
    BOOST_REQUIRE( result.regularTxsMap->at( 1 )->data == fields( 4 ).data );
    BOOST_REQUIRE( result.regularTxsMap->at( 1 )->to == fields( 4 ).to );
    BOOST_REQUIRE( result.regularTxsMap->count( 3 ) );
    BOOST_REQUIRE( !result.regularTxsMap->at( 3 ).has_value() );
}

// a regular transaction in the middle is left out: entries after it move down by one
BOOST_AUTO_TEST_CASE( regularLeftOut ) {
    auto result = rekeyDecryptedTransactions(
        decrypted( {}, { { 1, fields( 1 ) }, { 2, fields( 2 ) }, { 3, fields( 3 ) } } ),
        { 0, 1, 3 } );

    BOOST_REQUIRE_EQUAL( result.ctxTxsMap->size(), 0 );
    BOOST_REQUIRE_EQUAL( result.regularTxsMap->size(), 2 );
    BOOST_REQUIRE( result.regularTxsMap->at( 1 )->data == fields( 1 ).data );
    BOOST_REQUIRE( result.regularTxsMap->at( 2 )->data == fields( 3 ).data );
}

// nothing kept: empty maps, the input is not changed
BOOST_AUTO_TEST_CASE( nothingKept ) {
    auto input = decrypted( { { 0, args( 1 ) } }, { { 1, fields( 1 ) } } );
    auto result = rekeyDecryptedTransactions( input, {} );

    BOOST_REQUIRE( result.ctxTxsMap->empty() );
    BOOST_REQUIRE( result.regularTxsMap->empty() );
    BOOST_REQUIRE_EQUAL( input.ctxTxsMap->size(), 1 );
    BOOST_REQUIRE_EQUAL( input.regularTxsMap->size(), 1 );
}

// block order must follow consensus order
BOOST_AUTO_TEST_CASE( indexesMustIncrease ) {
    BOOST_REQUIRE_THROW( rekeyDecryptedTransactions( decrypted(), { 1, 0 } ), std::exception );
    BOOST_REQUIRE_THROW( rekeyDecryptedTransactions( decrypted(), { 1, 1 } ), std::exception );
}

BOOST_AUTO_TEST_SUITE_END()

#endif  // BITE
