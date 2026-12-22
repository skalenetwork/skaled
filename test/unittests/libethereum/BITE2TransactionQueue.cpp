/*
    Modifications Copyright (C) 2018-2026 SKALE Labs

    This file is part of cpp-ethereum.

    cpp-ethereum is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    cpp-ethereum is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with cpp-ethereum.  If not, see <http://www.gnu.org/licenses/>.
*/

#include <libconsensus/bite/Constants.h>
#include <libethereum/BITE2TransactionQueue.h>
#include <libethereum/Transaction.h>
#include <test/tools/libtesteth/TestHelper.h>

using namespace std;
using namespace dev;
using namespace dev::eth;
using namespace dev::test;

BOOST_FIXTURE_TEST_SUITE( BITE2TransactionQueueSuite, TestOutputHelperFixture )

#ifdef BITE

BOOST_AUTO_TEST_CASE( addCommitClear ) {
    BITE2TransactionQueue queue;

    bytes ctxData;
    ctxData.insert( ctxData.end(), std::begin( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ),
        std::end( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ) );

    Secret sec = Secret( "0x45a915e4d060149eb4365960e6a7a45f334393093061116b197e3240065ff2d8" );
    Transaction tx1( 0, 100, 21000, Address(), ctxData, 10, sec );
    tx1.checkIfCTXAndSet( ctxData );
    Transaction tx2( 1, 100, 21000, Address(), ctxData, 10, sec );
    tx2.checkIfCTXAndSet( ctxData );

    queue.addTemp( Transaction( tx1 ) );
    queue.addTemp( Transaction( tx2 ) );

    BOOST_REQUIRE_EQUAL( queue.debug_pendingBITE2Transactions().size(), 2 );

    queue.commitTemp();
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 2 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 0 ) == tx1 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 1 ) == tx2 );

    Transaction tx3( 2, 100, 21000, Address(), ctxData, 10, sec );
    tx3.checkIfCTXAndSet( ctxData );
    queue.addTemp( Transaction( tx3 ) );
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 3 );

    queue.clearTemp();
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 2 );

    BOOST_REQUIRE( queue.dropGood( tx1 ) );
    BOOST_REQUIRE( queue.dropGood( tx2 ) );
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 0 );
}

BOOST_AUTO_TEST_CASE( tempHashes ) {
    BITE2TransactionQueue queue;

    bytes ctxData;
    ctxData.insert( ctxData.end(), std::begin( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ),
        std::end( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ) );

    Secret sec = Secret( "0x45a915e4d060149eb4365960e6a7a45f334393093061116b197e3240065ff2d8" );
    Transaction tx1( 0, 100, 21000, Address(), ctxData, 10, sec );
    tx1.checkIfCTXAndSet( ctxData );
    Transaction tx2( 1, 100, 21000, Address(), ctxData, 10, sec );
    tx2.checkIfCTXAndSet( ctxData );
    Transaction tx3( 2, 100, 21000, Address(), ctxData, 10, sec );
    tx3.checkIfCTXAndSet( ctxData );

    queue.addTemp( Transaction( tx1 ) );

    std::vector< h256 > hashes = queue.getTempHashes();
    BOOST_REQUIRE_EQUAL( hashes.size(), 1 );
    BOOST_REQUIRE_EQUAL( hashes[0], tx1.sha3() );

    queue.addTemp( Transaction( tx2 ) );
    hashes = queue.getTempHashes();
    BOOST_REQUIRE_EQUAL( hashes.size(), 2 );
    BOOST_REQUIRE_EQUAL( hashes[1], tx2.sha3() );

    queue.commitTemp();
    hashes = queue.getTempHashes();
    BOOST_REQUIRE_EQUAL( hashes.size(), 0 );
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 2 );

    queue.addTemp( Transaction( tx3 ) );
    hashes = queue.getTempHashes();
    BOOST_REQUIRE_EQUAL( hashes.size(), 1 );
    BOOST_REQUIRE_EQUAL( hashes[0], tx3.sha3() );

    queue.clearTemp();
    hashes = queue.getTempHashes();
    BOOST_REQUIRE_EQUAL( hashes.size(), 0 );

    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 2 );
}

BOOST_AUTO_TEST_CASE( dropGood ) {
    BITE2TransactionQueue queue;
    Secret sec = Secret( "0x45a915e4d060149eb4365960e6a7a45f334393093061116b197e3240065ff2d8" );

    bytes ctxData;
    ctxData.insert( ctxData.end(), std::begin( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ),
        std::end( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ) );

    Transaction txCtx( 0, 100, 21000, Address(), ctxData, 0, sec );
    txCtx.checkIfCTXAndSet( ctxData );
    BOOST_REQUIRE( txCtx.isCTX() );

    Transaction txNormal( 0, 100, 21000, Address(), bytes(), 0, sec );
    txNormal.checkIfCTXAndSet( bytes() );
    BOOST_REQUIRE( !txNormal.isCTX() );

    queue.addTemp( Transaction( txCtx ) );
    queue.commitTemp();

    BOOST_REQUIRE( queue.dropGood( txCtx ) );

    Transaction txCtx2( 1, 100, 21000, Address(), ctxData, 0, sec );
    txCtx2.checkIfCTXAndSet( ctxData );

    queue.addTemp( Transaction( txCtx ) );
    queue.addTemp( Transaction( txCtx2 ) );
    queue.commitTemp();

    BOOST_REQUIRE( queue.dropGood( txCtx ) );
    BOOST_REQUIRE( queue.dropGood( txCtx2 ) );

    BOOST_REQUIRE_THROW( queue.addTemp( Transaction( txNormal ) ), std::invalid_argument );
    queue.commitTemp();

    BOOST_REQUIRE( !queue.dropGood( txNormal ) );
}

BOOST_AUTO_TEST_CASE( setQueueOnInit ) {
    BITE2TransactionQueue queue;
    Secret sec = Secret( "0x45a915e4d060149eb4365960e6a7a45f334393093061116b197e3240065ff2d8" );

    bytes ctxData;
    ctxData.insert( ctxData.end(), std::begin( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ),
        std::end( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ) );
    std::deque< Transaction > ctxs;
    for ( size_t i = 0; i < 5; ++i ) {
        Transaction txCtx( i, 100, 21000, Address(), ctxData, i, sec );
        txCtx.checkIfCTXAndSet( ctxData );
        ctxs.push_back( std::move( txCtx ) );
    }
    auto ctxsCopy = ctxs;
    queue.setQueueOnInit( std::move( ctxsCopy ) );
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 5 );

    Transaction ctx6( 5, 100, 21000, Address(), ctxData, 5, sec );
    ctx6.checkIfCTXAndSet( ctxData );
    queue.addTemp( Transaction( ctx6 ) );
    queue.clearTemp();
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 5 );
    BOOST_REQUIRE( queue.debug_pendingBITE2Transactions().at( 0 ) == ctxs[0] );
    BOOST_REQUIRE( queue.debug_pendingBITE2Transactions().at( 4 ) == ctxs[4] );
    queue.addTemp( Transaction( ctx6 ) );
    queue.commitTemp();
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 6 );
    BOOST_REQUIRE( queue.debug_pendingBITE2Transactions().at( 5 ) == ctx6 );
    ctxs.push_back( ctx6 );
    BOOST_REQUIRE( queue.debug_pendingBITE2Transactions() == ctxs );
}

BOOST_AUTO_TEST_CASE( clear ) {
    BITE2TransactionQueue queue;
    Secret sec = Secret( "0x45a915e4d060149eb4365960e6a7a45f334393093061116b197e3240065ff2d8" );

    bytes ctxData;
    ctxData.insert( ctxData.end(), std::begin( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ),
        std::end( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ) );
    Transaction txCtx( 0, 100, 21000, Address(), ctxData, 0, sec );
    txCtx.checkIfCTXAndSet( ctxData );

    queue.addTemp( Transaction( txCtx ) );

    Transaction txCtx1( 0, 100, 21000, Address(), ctxData, 1, sec );
    txCtx1.checkIfCTXAndSet( ctxData );

    queue.addTemp( Transaction( txCtx1 ) );
    queue.commitTemp();

    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 2 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 0 ) == txCtx );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 1 ) == txCtx1 );

    BOOST_REQUIRE( queue.dropGood( txCtx ) );
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 1 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 0 ) == txCtx1 );

    Transaction txCtx2( 0, 100, 21000, Address(), ctxData, 2, sec );
    txCtx2.checkIfCTXAndSet( ctxData );

    queue.addTemp( Transaction( txCtx2 ) );
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 2 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 0 ) == txCtx1 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 1 ) == txCtx2 );

    queue.clearTemp();
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 1 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 0 ) == txCtx1 );

    queue.addTemp( Transaction( txCtx2 ) );
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 2 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 0 ) == txCtx1 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 1 ) == txCtx2 );

    queue.commitTemp();
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 2 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 0 ) == txCtx1 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 1 ) == txCtx2 );

    BOOST_REQUIRE( queue.dropGood( txCtx1 ) );
    BOOST_REQUIRE( queue.dropGood( txCtx2 ) );
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 0 );
}

BOOST_AUTO_TEST_CASE( matchingPrefixOrigins ) {
    BITE2TransactionQueue queue;
    Secret sec = Secret( "0x45a915e4d060149eb4365960e6a7a45f334393093061116b197e3240065ff2d8" );

    bytes ctxData;
    ctxData.insert( ctxData.end(), std::begin( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ),
        std::end( BITE2_FUNCTION_SELECTOR_AS_BYTE_ARRAY ) );

    auto makeCTX = [&]( u256 _nonce, unsigned _origin ) {
        Transaction ctx( 0, 100, 21000, Address(), ctxData, _nonce, sec );
        ctx.checkIfCTXAndSet( ctxData );
        ctx.setCTXOrigin( h256( _origin ) );
        return ctx;
    };

    // nothing pending: nothing matches
    BOOST_REQUIRE( queue.getMatchingPrefixOrigins( {} ).empty() );
    BOOST_REQUIRE( queue.getMatchingPrefixOrigins( { makeCTX( 0, 1 ) } ).empty() );

    Transaction a = makeCTX( 0, 1 ), b = makeCTX( 1, 2 ), c = makeCTX( 2, 3 );
    queue.addTemp( Transaction( a ) );
    queue.addTemp( Transaction( b ) );
    queue.addTemp( Transaction( c ) );
    queue.commitTemp();

    // the origins come from the queue, in order
    BOOST_REQUIRE( queue.getMatchingPrefixOrigins( { a, b, c } ) ==
                   std::vector< h256 >( { h256( 1 ), h256( 2 ), h256( 3 ) } ) );
    BOOST_REQUIRE( queue.getMatchingPrefixOrigins( { a, b } ) ==
                   std::vector< h256 >( { h256( 1 ), h256( 2 ) } ) );
    BOOST_REQUIRE( queue.getMatchingPrefixOrigins( {} ).empty() );

    // the front is skipped or the order differs: nothing matches
    BOOST_REQUIRE( queue.getMatchingPrefixOrigins( { b } ).empty() );
    BOOST_REQUIRE( queue.getMatchingPrefixOrigins( { b, a } ).empty() );

    // matching stops at the first entry that differs
    BOOST_REQUIRE(
        queue.getMatchingPrefixOrigins( { a, c } ) == std::vector< h256 >( { h256( 1 ) } ) );
    BOOST_REQUIRE(
        queue.getMatchingPrefixOrigins( { a, a } ) == std::vector< h256 >( { h256( 1 ) } ) );

    // an entry that is not pending, past the end of the queue
    Transaction d = makeCTX( 3, 4 );
    BOOST_REQUIRE( queue.getMatchingPrefixOrigins( { a, b, c, d } ) ==
                   std::vector< h256 >( { h256( 1 ), h256( 2 ), h256( 3 ) } ) );

    // same bytes, but not flagged as CTX
    Transaction notFlagged( 0, 100, 21000, Address(), ctxData, 0, sec );
    BOOST_REQUIRE( notFlagged.sha3() == a.sha3() );
    BOOST_REQUIRE( !notFlagged.isCTX() );
    BOOST_REQUIRE( queue.getMatchingPrefixOrigins( { notFlagged } ).empty() );

    // the queue itself is not changed
    BOOST_REQUIRE_EQUAL( queue.pendingBITE2Transactions()->size(), 3 );
    BOOST_REQUIRE( queue.pendingBITE2Transactions()->at( 0 ) == a );
}

#endif

BOOST_AUTO_TEST_SUITE_END()
