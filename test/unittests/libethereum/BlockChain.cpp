/*
    Modifications Copyright (C) 2018-2019 SKALE Labs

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
/** @file fullblockchain.cpp
 * @author Dimitry Khokhlov <dimitry@ethdev.com>
 * @date 2015
 * Blockchain test functions.
 */

#include <libethereum/Block.h>
#include <libethereum/BlockChain.h>
#include <libethereum/ChainParams.h>
#include <libethereum/GenesisInfo.h>
#include <test/tools/libtesteth/BlockChainHelper.h>
#include <test/tools/libtesteth/TestHelper.h>

#include <atomic>
#include <thread>

using namespace std;
using namespace dev;
using namespace dev::eth;
using namespace dev::test;

extern unsigned c_maxCacheSize;
extern unsigned c_minCacheSize;

namespace {

class CacheLimits {
public:
    CacheLimits( unsigned _min, unsigned _max ) {
        c_minCacheSize = _min;
        c_maxCacheSize = _max;
    }
    ~CacheLimits() {
        c_minCacheSize = m_min;
        c_maxCacheSize = m_max;
    }

private:
    unsigned const m_min = c_minCacheSize;
    unsigned const m_max = c_maxCacheSize;
};

unsigned cachedBytes( BlockChain const& _bc ) {
    BlockChain::Statistics const stat = _bc.usage( true );
    return stat.memTotal() - stat.memBlockHashes;
}

}  // namespace
namespace utf = boost::unit_test;

BOOST_FIXTURE_TEST_SUITE( BlockChainFrontierSuite, FrontierNoProofTestFixture )

BOOST_AUTO_TEST_CASE( output ) {
    TestBlock genesis = TestBlockChain::defaultGenesisBlock();
    TestBlockChain bc( genesis );

    TestBlock block;
    block.mine( bc );
    bc.addBlock( block );

    std::stringstream buffer;
    buffer << bc.getInterface();
    BOOST_REQUIRE( buffer.str().size() == 139 );
    buffer.str( std::string() );
}

BOOST_AUTO_TEST_CASE( opendb ) {
    TestBlock genesis = TestBlockChain::defaultGenesisBlock();
    TransientDirectory tempDirBlockchain;
    std::shared_ptr< ChainParams > p( new ChainParams(
        genesisInfo( eth::Network::TransitionnetTest ), genesis.bytes(), genesis.accountMap() ) );
    BlockChain bc( p, tempDirBlockchain.path(), false, WithExisting::Kill );
    auto is_critical = []( std::exception const& _e ) {
        return string( _e.what() ).find( "DatabaseAlreadyOpen" ) != string::npos;
    };
    BOOST_CHECK_EXCEPTION(
        try { BlockChain bc2( p, tempDirBlockchain.path(), true, WithExisting::Verify ); } catch (
            const std::exception& ex ) { rethrow_most_nested( ex ); },
        DatabaseAlreadyOpen, is_critical );
}

BOOST_AUTO_TEST_CASE( Mining_1_mineBlockWithTransaction ) {
    TestBlockChain bc( TestBlockChain::defaultGenesisBlock() );
    u256 nonce = 1;

    TestTransaction tr = TestTransaction::defaultTransaction( nonce );
    TestBlock block;
    block.addTransaction( tr );
    block.mine( bc );
    bc.addBlock( block );
    BOOST_REQUIRE( bc.getInterface().transactions().size() > 0 );
}

BOOST_AUTO_TEST_CASE( Mining_2_mineUncles ) {
    TestBlockChain bc( TestBlockChain::defaultGenesisBlock() );
    TestTransaction tr = TestTransaction::defaultTransaction();  // nonce 1
    TestBlock block;
    block.addTransaction( tr );
    block.mine( bc );
    bc.addBlock( block );

    TestBlock uncleBlock;
    uncleBlock.mine( bc );
    TestBlock uncleBlock2;
    uncleBlock2.mine( bc );

    sleep( 1 );
    TestTransaction tr2 = TestTransaction::defaultTransaction( 2 );  // nonce 2
    TestBlock block2;
    block2.addTransaction( tr2 );
    block2.mine( bc );
    bc.addBlock( block2 );
}


/*

Often broken test disabled 5th September 2016, until we have time to
troubleshoot the root cause.

See https://github.com/ethereum/cpp-ethereum/issues/3256.

(Mining_3_mineBlockWithUncles)
{
    TestBlockChain bc(TestBlockChain::defaultGenesisBlock());
    TestTransaction tr = TestTransaction::defaultTransaction(1); //nonce = 1
    TestBlock block;
    block.addTransaction(tr);
    block.mine(bc);
    bc.addBlock(block);

    TestBlock uncleBlock;
    uncleBlock.mine(bc);
    TestBlock uncleBlock2;
    uncleBlock2.mine(bc);

    TestTransaction tr2 = TestTransaction::defaultTransaction(2);
    TestBlock block2;
    block2.addTransaction(tr2);
    block2.mine(bc);
    bc.addBlock(block2);

    TestTransaction tr3 = TestTransaction::defaultTransaction(3);
    TestBlock block3;
    block3.addUncle(uncleBlock);
    bc.syncUncles(block3.uncles());
    block3.addTransaction(tr3);
    block3.mine(bc);
    bc.addBlock(block3);
    BOOST_REQUIRE(bc.interface().info().number() == 3);
    BOOST_REQUIRE(bc.interface().info(uncleBlock.blockHeader().hash()) == uncleBlock.blockHeader());
}
*/


/*

Often broken test disabled 5th September 2016, until we have time to
troubleshoot the root cause.

See https://github.com/ethereum/cpp-ethereum/issues/3059.

(Mining_4_BlockQueueSyncing)
{
    TestBlockChain bc(TestBlockChain::defaultGenesisBlock());
    TestBlockChain bc2(TestBlockChain::defaultGenesisBlock());

    TestBlock block;
    block.mine(bc2);
    bc2.addBlock(block);
    TestBlock block2;
    block2.mine(bc2);

    BlockQueue uncleBlockQueue;
    uncleBlockQueue.setChain(bc2.interface());
    ImportResult importIntoQueue = uncleBlockQueue.import(&block2.bytes(), false);
    BOOST_REQUIRE(importIntoQueue == ImportResult::Success);
    this_thread::sleep_for(chrono::seconds(2));

    BlockChain& bcRef = bc.interfaceUnsafe();
    bcRef.sync(uncleBlockQueue, bc.testGenesis().state().db(), unsigned(4));

    //Attempt import block5 to another blockchain
    pair<ImportResult, ImportRoute> importAttempt;
    importAttempt = bcRef.attemptImport(block2.bytes(), bc.testGenesis().state().db());
    BOOST_REQUIRE(importAttempt.first == ImportResult::UnknownParent);

    //Insert block5 to another blockchain
    auto is_critical = []( std::exception const& _e) { cnote << _e.what(); return true; };
    BOOST_CHECK_EXCEPTION(bcRef.insert(block2.bytes(), block2.receipts()), UnknownParent,
is_critical);

    //Get status of block5 in the block queue based on block5's chain (block5 imported into queue
but not imported into chain)
    //BlockQueue(bc2) changed by sync function of original bc
    QueueStatus status = uncleBlockQueue.blockStatus(block2.blockHeader().hash());
    BOOST_REQUIRE_MESSAGE(status == QueueStatus::Bad, "Received Queue Status: " + toString(status) +
" Expected Queue Status: " + toString(QueueStatus::Bad));
}
*/

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE( BlockChainMainNetworkSuite, MainNetworkNoProofTestFixture )

BOOST_AUTO_TEST_CASE( Mining_5_BlockFutureTime ) {
    TestBlockChain bc( TestBlockChain::defaultGenesisBlock() );

    TestBlock uncleBlock;
    uncleBlock.mine( bc );

    BlockHeader uncleHeader = uncleBlock.blockHeader();
    uncleHeader.setTimestamp( uncleHeader.timestamp() + 10000 );
    uncleBlock.setBlockHeader( uncleHeader );
    uncleBlock.updateNonce( bc );

    BlockQueue uncleBlockQueue;
    uncleBlockQueue.setChain( bc.getInterface() );
    uncleBlockQueue.import( &uncleBlock.bytes(), false );
    std::this_thread::sleep_for( std::chrono::seconds( 2 ) );

    BlockChain& bcRef = bc.interfaceUnsafe();
    bcRef.sync( uncleBlockQueue, bc.testGenesis().mutableState(), unsigned( 4 ) );
    BOOST_REQUIRE(
        uncleBlockQueue.blockStatus( uncleBlock.blockHeader().hash() ) == QueueStatus::Unknown );

    pair< ImportResult, ImportRoute > importAttempt;
    importAttempt = bcRef.attemptImport( uncleBlock.bytes(), bc.testGenesis().mutableState() );
    BOOST_REQUIRE( importAttempt.first == ImportResult::FutureTimeKnown );
}

bool onBadwasCalled = false;
void onBad( Exception& ) {
    onBadwasCalled = true;
}

BOOST_AUTO_TEST_CASE( attemptImport ) {
    // UnknownParent
    // Success
    // AlreadyKnown
    // FutureTimeKnown
    // Malformed

    TestBlockChain bc( TestBlockChain::defaultGenesisBlock() );
    u256 nonce = 1;
    TestTransaction tr = TestTransaction::defaultTransaction( nonce );
    TestBlock block;
    block.addTransaction( tr );
    block.mine( bc );

    pair< ImportResult, ImportRoute > importAttempt;
    BlockChain& bcRef = bc.interfaceUnsafe();
    bcRef.setOnBad( onBad );

    importAttempt = bcRef.attemptImport( block.bytes(), bc.testGenesis().mutableState() );
    BOOST_REQUIRE( importAttempt.first == ImportResult::Success );

    importAttempt = bcRef.attemptImport( block.bytes(), bc.testGenesis().mutableState() );
    BOOST_REQUIRE( importAttempt.first == ImportResult::AlreadyKnown );

    bytes blockBytes = block.bytes();
    blockBytes[0] = 0;
    importAttempt = bcRef.attemptImport( blockBytes, bc.testGenesis().mutableState() );
    BOOST_REQUIRE( importAttempt.first == ImportResult::Malformed );
    BOOST_REQUIRE( onBadwasCalled == true );
}

BOOST_AUTO_TEST_CASE( updateStats ) {
    TestBlockChain bc( TestBlockChain::defaultGenesisBlock() );
    BlockChain& bcRef = bc.interfaceUnsafe();

    BlockChain::Statistics stat = bcRef.usage();
    BOOST_CHECK_EQUAL( stat.memBlockHashes, 0 );
    BOOST_CHECK_EQUAL( stat.memBlocks, 0 );
    BOOST_CHECK_EQUAL( stat.memDetails, 0 );
    BOOST_CHECK_EQUAL( stat.memLogBlooms, 0 );
    BOOST_CHECK_EQUAL( stat.memReceipts, 0 );
    BOOST_CHECK_EQUAL( stat.memTotal(), 0 );
    BOOST_CHECK_EQUAL( stat.memTransactionAddresses, 0 );

    u256 nonce = 1;
    TestTransaction tr = TestTransaction::defaultTransaction( nonce );
    TestBlock block;
    block.addTransaction( tr );
    block.mine( bc );
    bc.addBlock( block );

    stat = bcRef.usage( true );
    BOOST_CHECK_EQUAL( stat.memBlockHashes, 0 );

    unsigned const memBlocksExpected = block.bytes().size() + 64;
    BOOST_CHECK_EQUAL( stat.memBlocks, memBlocksExpected );

    // At least one genesis block detail (BlockDetails::size ≈ 100+) plus cache overhead (64).
    BOOST_CHECK_GE( stat.memDetails, 64u );
    BOOST_CHECK_GE( stat.memLogBlooms, 64u );
    BOOST_CHECK_EQUAL( stat.memReceipts, 0 );
    BOOST_CHECK_EQUAL( stat.memTransactionAddresses, 0 );

    // Verify memTotal() correctly sums all individual fields
    unsigned totalExpected = stat.memBlocks + stat.memDetails + stat.memLogBlooms +
                             stat.memReceipts + stat.memTransactionAddresses + stat.memBlockHashes;
#ifdef BITE
    totalExpected += stat.memDecryptedTransactionsData;
    totalExpected += stat.memCtxOrigin;
#endif  // BITE
    BOOST_CHECK_EQUAL( stat.memTotal(), totalExpected );

    // memchache size 33554432 - 3500 blocks before cache to be cleared
    bcRef.garbageCollect( true );
}

BOOST_AUTO_TEST_CASE( garbageCollectEndsWhenNothingIsLeftToEvict, *boost::unit_test::timeout( 60 ) ) {
    TestBlockChain bc( TestBlockChain::defaultGenesisBlock() );
    BlockChain& bcRef = bc.interfaceUnsafe();
    CacheLimits limits( 0, 1 );

    // the details of the genesis block are cached without being tracked for eviction
    BOOST_REQUIRE_GT( cachedBytes( bcRef ), 0 );
    bcRef.garbageCollect( true );
    BOOST_CHECK_GT( cachedBytes( bcRef ), 0 );
}

BOOST_AUTO_TEST_CASE( cacheFilledDuringGarbageCollectionStaysEvictable ) {
    TestBlockChain bc( TestBlockChain::defaultGenesisBlock() );
    BlockChain& bcRef = bc.interfaceUnsafe();
    u256 nonce = 1;
    TestBlock block;
    block.addTransaction( TestTransaction::defaultTransaction( nonce ) );
    block.mine( bc );
    bc.addBlock( block );
    h256 const hash = block.blockHeader().hash();

    CacheLimits limits( 0, 1 );
    bcRef.garbageCollect( true );
    unsigned const notEvictable = cachedBytes( bcRef );

    std::atomic_bool stop{ false };
    std::atomic_bool allFound{ true };
    std::vector< std::thread > readers;
    for ( unsigned i = 0; i < 8; ++i )
        readers.emplace_back( [&] {
            while ( !stop )
                if ( bcRef.block( hash ).empty() || bcRef.headerData( hash ).empty() ||
                     !bcRef.details( hash ) || bcRef.receipts( hash ).receipts.size() != 1 )
                    allFound = false;
        } );
    for ( unsigned i = 0; i < 20000; ++i )
        bcRef.garbageCollect( true );
    stop = true;
    for ( std::thread& reader : readers )
        reader.join();
    BOOST_CHECK( allFound );

    BOOST_REQUIRE_GT( cachedBytes( bcRef ), notEvictable );
    bcRef.garbageCollect( true );
    BOOST_CHECK_EQUAL( cachedBytes( bcRef ), notEvictable );
}

BOOST_AUTO_TEST_CASE(
    invalidJsonThrows, *boost::unit_test::precondition( dev::test::run_not_express ) ) {
    h256 emptyStateRoot;
    /* Below, a comma is missing between fields. */
    BOOST_CHECK_THROW(
        ChainParams( "{ \"sealEngine\" : \"unknown\" \"accountStartNonce\" : \"3\" }" ),
        json_spirit::Error_position );
}

BOOST_AUTO_TEST_CASE( unknownFieldThrows ) {
    h256 emptyStateRoot;
    /* Below, an unknown field is passed. */
    BOOST_CHECK_THROW( ChainParams( "{ \"usuallyNotThere\" : \"unknown\" }" ), UnknownField );
}

BOOST_AUTO_TEST_SUITE_END()
