/*
    Modifications Copyright (C) 2026 SKALE Labs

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
/** @file SingleCommitSelfDestructTests.cpp
 * @date 2026
 * SingleCommitSelfDestructPatch: when the state is committed once per block, what a transaction
 * puts at the address of an account destroyed by SELFDESTRUCT earlier in the block is committed.
 */

#include <libdevcore/TransientDirectory.h>
#include <libethashseal/GenesisInfo.h>
#include <libethcore/BlockHeader.h>
#include <libethereum/ChainParams.h>
#include <libethereum/LastBlockHashesFace.h>
#include <libethereum/SchainPatch.h>
#include <libethereum/Transaction.h>
#include <libskale/State.h>
#include <test/tools/libtesteth/TestOutputHelper.h>
#include <boost/test/unit_test.hpp>

#include <vector>

using namespace dev;
using namespace dev::eth;
using namespace dev::test;
using skale::BaseState;
using skale::Permanence;
using skale::State;

// FAIR does not delete accounts on SELFDESTRUCT
#ifndef FAIR
namespace {

// Keeps value sent to it, self-destructs when called without value:
// CALLVALUE ISZERO PUSH1 6 JUMPI STOP JUMPDEST CALLER SELFDESTRUCT
bytes const c_contractCode = fromHex( "3415600657005b33ff" );
// CREATE2 with the call data as initcode, salt 0 and value 0
bytes const c_factoryCode = fromHex( "36600060003760003660006000f500" );
// SSTORE(3, SLOAD(1)) SSTORE(2, 7), then deploys c_contractCode
bytes const c_initcode = fromHex( "6001546003556007600255683415600657005b33ff60005260096017f3" );
// SSTORE(2, 7), then deploys c_contractCode
bytes const c_freshInitcode = fromHex( "6007600255683415600657005b33ff60005260096017f3" );

// Restores the default SchainPatch parameters (every patch disabled) when a test ends.
struct SchainPatchGuard {
    ~SchainPatchGuard() {
        ChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
        SchainPatch::init( cp );
        SchainPatch::useLatestBlockTimestamp( 0 );
    }
};

class LastBlockHashes : public LastBlockHashesFace {
public:
    h256s precedingHashes( h256 const& ) const override { return h256s( 256, h256() ); }
    void clear() override {}
};

// A state DB in which the tests execute the transactions of block 1.
class TestChain {
public:
    explicit TestChain( ChainParams const& _chainParams ) : m_chainParams( _chainParams ) {
        m_state.setStorageLimit( 1 << 20 );
    }

    void setGenesis( AccountMap const& _accounts ) { m_state.populateFrom( _accounts ); }

    EnvInfo envInfo() const {
        BlockHeader header;
        header.setNumber( 1 );
        header.setGasLimit( 10000000 );
        header.setTimestamp( 1 );
        return EnvInfo{ header, m_lastBlockHashes, 1, 0, m_chainParams.getChainId() };
    }

    // With Permanence::Committed, commits the state after the transaction as Block::execute does
    // without SingleStateCommitPerBlockPatch.
    void execute( Transaction const& _tx, Permanence _permanence ) {
        auto const result = m_state.execute(
            envInfo(), m_chainParams, _tx, _permanence, OnOpFunc(), m_transactionIndex++ );
        BOOST_REQUIRE( result.first.excepted == TransactionException::None );
        if ( _permanence == Permanence::Committed )
            m_state = m_state.createStateCopyAndClearCaches();
    }

    // Commits block 1 as Block::runCommit does with SingleStateCommitPerBlockPatch.
    void commitBlock() { m_state.commit( CommitBehaviour::RemoveEmptyAccounts, 1 ); }

    /// @returns a State that reads the DB
    State committed() const { return m_state.createStateCopyAndClearCaches(); }

    State& state() { return m_state; }

private:
    ChainParams const& m_chainParams;
    LastBlockHashes m_lastBlockHashes;
    TransientDirectory m_dir;
    State m_state{ 0, m_dir.path(), h256{}, BaseState::Empty };
    int64_t m_transactionIndex = 0;
};

Address create2Address( Address const& _factory, bytes const& _initcode ) {
    u256 const salt = 0;
    return right160(
        sha3( bytes{ 0xff } + _factory.asBytes() + toBigEndian( salt ) + sha3( _initcode ) ) );
}

void checkSameState( State const& _a, State const& _b, std::vector< Address > const& _addresses,
    bool _storageUsedTotal = true ) {
    for ( Address const& address : _addresses ) {
        BOOST_CHECK_EQUAL( _a.addressInUse( address ), _b.addressInUse( address ) );
        BOOST_CHECK_EQUAL( _a.balance( address ), _b.balance( address ) );
        BOOST_CHECK_EQUAL( _a.getNonce( address ), _b.getNonce( address ) );
        BOOST_CHECK( _a.code( address ) == _b.code( address ) );
        BOOST_CHECK( _a.storage( address ) == _b.storage( address ) );
        BOOST_CHECK_EQUAL( _a.storageUsed( address ), _b.storageUsed( address ) );
    }
    if ( _storageUsedTotal )
        BOOST_CHECK_EQUAL( _a.storageUsedTotal(), _b.storageUsedTotal() );
}

// The factory re-creates the destroyed contract with CREATE2.
class SelfDestructFixture : public TestOutputHelperFixture {
public:
    SelfDestructFixture() {
        activatePatches( true );
        m_chain.setGenesis( genesis() );
    }

    // Activates the patches of a chain that commits the state once per block, and the fix at
    // _fixTimestamp if _fixed.
    void activatePatches( bool _fixed, bool _storageDestruction = true, time_t _fixTimestamp = 1 ) {
        m_chainParams.setPatchTimestamps( { { SchainPatchEnum::ContractStorageZeroValuePatch, 1 },
            { SchainPatchEnum::ContractStoragePatch, 1 },
            { SchainPatchEnum::StorageDestructionPatch, _storageDestruction ? 1 : 0 },
            { SchainPatchEnum::SingleStateCommitPerBlockPatch, 1 },
            { SchainPatchEnum::SingleCommitSelfDestructPatch, _fixed ? _fixTimestamp : 0 } } );
        SchainPatch::init( m_chainParams );
        SchainPatch::useLatestBlockTimestamp( 1 );
    }

    AccountMap genesis() const {
        AccountMap accounts;
        accounts[m_sender.address()] = Account( 0, 100 );
        Account factory( 1, 0 );
        factory.setCode( bytes( c_factoryCode ), 0 );
        accounts[m_factory] = factory;
        Account contract( 1, 5 );
        contract.setCode( bytes( c_contractCode ), 0 );
        contract.setStorage( 1, 0x42 );
        accounts[m_contract] = contract;
        return accounts;
    }

    Transaction transaction( Address const& _to, u256 const& _value, bytes const& _data = {} ) {
        Transaction tx( _value, 0, 1000000, _to, _data, m_nonce++ );
        tx.forceChainId( m_chainParams.getChainId() );
        tx.ignoreExternalGas();
        tx.sign( m_sender.secret() );
        return tx;
    }

    Transaction destroyContract() { return transaction( m_contract, 0 ); }
    Transaction recreateContract() { return transaction( m_factory, 0, c_initcode ); }
    Transaction sendToContract() { return transaction( m_contract, 11 ); }

    // Executes the transactions of _sequence (d destroys the contract, r re-creates it, s sends it
    // value) as one block committed once and as a block committed after each transaction, and
    // checks that both give the same accounts.
    void checkMatchesCommitPerTransaction( std::string const& _sequence, bool _storageUsedTotal ) {
        m_nonce = 0;
        TestChain block( m_chainParams );
        block.setGenesis( genesis() );
        TestChain perTransaction( m_chainParams );
        perTransaction.setGenesis( genesis() );
        for ( char const step : _sequence ) {
            Transaction const tx = step == 'd' ? destroyContract() :
                                   step == 'r' ? recreateContract() :
                                                 sendToContract();
            block.execute( tx, Permanence::BlockCommitted );
            perTransaction.execute( tx, Permanence::Committed );
        }
        block.commitBlock();

        BOOST_TEST_CONTEXT( "sequence " << _sequence )
        checkSameState( block.committed(), perTransaction.committed(),
            { m_sender.address(), m_factory, m_contract }, _storageUsedTotal );
    }

    SchainPatchGuard m_guard;
    ChainParams m_chainParams{ genesisInfo( Network::ConstantinopleTest ) };
    KeyPair const m_sender{ KeyPair::create() };
    Address const m_factory{ 0xfac };
    Address const m_contract{ create2Address( m_factory, c_initcode ) };
    Address const m_freshContract{ create2Address( m_factory, c_freshInitcode ) };
    u256 m_nonce = 0;
    TestChain m_chain{ m_chainParams };
};

}  // namespace
#endif  // FAIR

BOOST_FIXTURE_TEST_SUITE( SingleCommitSelfDestructTests, TestOutputHelperFixture )

BOOST_AUTO_TEST_CASE( patchNameMapsBothWays ) {
    BOOST_REQUIRE( getEnumForPatchName( "SingleCommitSelfDestructPatch" ) ==
                   SchainPatchEnum::SingleCommitSelfDestructPatch );
    BOOST_REQUIRE_EQUAL( getPatchNameForEnum( SchainPatchEnum::SingleCommitSelfDestructPatch ),
        "SingleCommitSelfDestructPatch" );
}

#ifndef FAIR

BOOST_FIXTURE_TEST_CASE( recreatedContractIsCommitted, SelfDestructFixture ) {
    m_chain.execute( destroyContract(), Permanence::BlockCommitted );
    m_chain.execute( recreateContract(), Permanence::BlockCommitted );
    m_chain.commitBlock();

    State state = m_chain.committed();
    BOOST_CHECK_EQUAL( state.getNonce( m_contract ), 1 );
    BOOST_CHECK( state.code( m_contract ) == c_contractCode );
    BOOST_CHECK_EQUAL( state.storage( m_contract, 2 ), 7 );
    // The new contract did not see the storage of the destroyed one, which is deleted
    BOOST_CHECK_EQUAL( state.storage( m_contract, 3 ), 0 );
    BOOST_CHECK_EQUAL( state.storage( m_contract, 1 ), 0 );
#ifdef HISTORIC_STATE
    HistoricState& historic = state.mutableHistoricState();
    BOOST_CHECK_EQUAL( historic.getNonce( m_contract ), 1 );
    BOOST_CHECK( historic.code( m_contract ) == c_contractCode );
    BOOST_CHECK_EQUAL( historic.storage( m_contract, 2 ), 7 );
    BOOST_CHECK_EQUAL( historic.storage( m_contract, 1 ), 0 );
#endif
}

BOOST_FIXTURE_TEST_CASE( valueSentToDestroyedContractIsCommitted, SelfDestructFixture ) {
    m_chain.execute( destroyContract(), Permanence::BlockCommitted );
    m_chain.execute( sendToContract(), Permanence::BlockCommitted );
    m_chain.commitBlock();

    State state = m_chain.committed();
    BOOST_CHECK_EQUAL( state.balance( m_contract ), 11 );
    BOOST_CHECK_EQUAL( state.getNonce( m_contract ), 0 );
    BOOST_CHECK( state.code( m_contract ).empty() );
    BOOST_CHECK_EQUAL( state.storage( m_contract, 1 ), 0 );
#ifdef HISTORIC_STATE
    HistoricState& historic = state.mutableHistoricState();
    BOOST_CHECK_EQUAL( historic.balance( m_contract ), 11 );
    BOOST_CHECK( historic.code( m_contract ).empty() );
    BOOST_CHECK_EQUAL( historic.storage( m_contract, 1 ), 0 );
#endif
}

BOOST_FIXTURE_TEST_CASE( contractDestroyedTwiceLeavesOnlyLaterValue, SelfDestructFixture ) {
    m_chain.execute( destroyContract(), Permanence::BlockCommitted );
    m_chain.execute( recreateContract(), Permanence::BlockCommitted );
    m_chain.execute( destroyContract(), Permanence::BlockCommitted );
    m_chain.execute( sendToContract(), Permanence::BlockCommitted );
    m_chain.commitBlock();

    State const state = m_chain.committed();
    BOOST_CHECK_EQUAL( state.balance( m_contract ), 11 );
    BOOST_CHECK( state.code( m_contract ).empty() );
    BOOST_CHECK( state.storage( m_contract ).empty() );
}

BOOST_FIXTURE_TEST_CASE( rolledBackChangeDoesNotRestoreDestroyedContract, SelfDestructFixture ) {
    m_chain.execute( destroyContract(), Permanence::BlockCommitted );
    State& state = m_chain.state();
    size_t const savepoint = state.savepoint();
    state.addBalance( m_contract, 1 );
    state.rollback( savepoint );
    BOOST_CHECK( !state.addressInUse( m_contract ) );

    m_chain.commitBlock();
    BOOST_CHECK( !m_chain.committed().addressInUse( m_contract ) );
}

// The address is not in the DB when the block commit deletes it
BOOST_FIXTURE_TEST_CASE( contractCreatedAndDestroyedInBlockIsNotCommitted, SelfDestructFixture ) {
    BOOST_REQUIRE( !m_chain.state().addressInUse( m_freshContract ) );
    m_chain.execute( transaction( m_factory, 0, c_freshInitcode ), Permanence::BlockCommitted );
    BOOST_CHECK_EQUAL( m_chain.state().storage( m_freshContract, 2 ), 7 );
    m_chain.execute( transaction( m_freshContract, 0 ), Permanence::BlockCommitted );
    m_chain.commitBlock();

    State state = m_chain.committed();
    BOOST_CHECK( !state.addressInUse( m_freshContract ) );
    BOOST_CHECK( state.storage( m_freshContract ).empty() );
#ifdef HISTORIC_STATE
    BOOST_CHECK( !state.mutableHistoricState().addressInUse( m_freshContract ) );
#endif
}

BOOST_FIXTURE_TEST_CASE( revertedExecutionForgetsDestroyedContract, SelfDestructFixture ) {
    m_chain.execute( destroyContract(), Permanence::BlockCommitted );
    State& state = m_chain.state();
    BOOST_REQUIRE( !state.addressInUse( m_contract ) );

    // Drops the changes of the block, so the contract is the one in the DB again
    m_chain.execute( sendToContract(), Permanence::Reverted );
    BOOST_CHECK( state.addressInUse( m_contract ) );
    BOOST_CHECK_EQUAL( state.balance( m_contract ), 5 );
    BOOST_CHECK_EQUAL( state.storage( m_contract, 1 ), 0x42 );
}

// The block after which the patch activates still deletes what is put at a destroyed address
BOOST_FIXTURE_TEST_CASE( patchIsInactiveBeforeItsTimestamp, SelfDestructFixture ) {
    activatePatches( true, true, 2 );
    m_chain.execute( destroyContract(), Permanence::BlockCommitted );
    m_chain.execute( sendToContract(), Permanence::BlockCommitted );
    m_chain.commitBlock();

    BOOST_CHECK( !m_chain.committed().addressInUse( m_contract ) );
}

// Committing this block once gives the state, storage usage included, that committing after each
// of its transactions gives. See accountsMatchCommitPerTransaction for where the total differs.
BOOST_FIXTURE_TEST_CASE( blockCommitMatchesCommitPerTransaction, SelfDestructFixture ) {
    std::vector< Transaction > const transactions{ destroyContract(), recreateContract(),
        sendToContract() };
    TestChain perTransaction( m_chainParams );
    perTransaction.setGenesis( genesis() );
    for ( Transaction const& tx : transactions ) {
        m_chain.execute( tx, Permanence::BlockCommitted );
        perTransaction.execute( tx, Permanence::Committed );
    }
    m_chain.commitBlock();

    checkSameState( m_chain.committed(), perTransaction.committed(),
        { m_sender.address(), m_factory, m_contract } );
}

// The accounts match also when a contract re-created in the block is destroyed in it again. The
// total storage usage is not compared: destroying a contract whose storage is not in the DB yet
// subtracts that storage, destroying one whose storage is in the DB does not.
BOOST_FIXTURE_TEST_CASE( accountsMatchCommitPerTransaction, SelfDestructFixture ) {
    for ( char const* const sequence : { "d", "dr", "ds", "dd", "sd", "drs", "dsr", "dsd", "dss",
              "sdr", "drd", "drdr", "drds", "drsd", "dsrd", "dsdr", "drdrd" } )
        checkMatchesCommitPerTransaction( sequence, false );
}

// Without StorageDestructionPatch a destroyed contract keeps its storage in the DB. The block
// matches a commit per transaction as long as no contract re-created in it is destroyed again:
// the storage that contract wrote is not in the DB yet and is dropped with it.
BOOST_FIXTURE_TEST_CASE( withoutStorageDestructionMatchesCommitPerTransaction,
    SelfDestructFixture ) {
    activatePatches( true, false );
    for ( char const* const sequence :
        { "d", "dr", "ds", "dd", "sd", "drs", "dsr", "dsd", "dss", "sdr", "dsdr" } )
        checkMatchesCommitPerTransaction( sequence, true );
}

BOOST_FIXTURE_TEST_CASE( withoutPatchBlockCommitDeletesDestroyedAddress, SelfDestructFixture ) {
    activatePatches( false );
    m_chain.execute( destroyContract(), Permanence::BlockCommitted );
    m_chain.execute( recreateContract(), Permanence::BlockCommitted );
    m_chain.execute( sendToContract(), Permanence::BlockCommitted );
    m_chain.commitBlock();

    BOOST_CHECK( !m_chain.committed().addressInUse( m_contract ) );
}

#ifdef HISTORIC_STATE
// debug_trace* replays the transactions of a block on the historic state of the previous block
BOOST_FIXTURE_TEST_CASE( historicReplayDoesNotFindDestroyedContract, SelfDestructFixture ) {
    std::vector< Transaction > const transactions{ destroyContract(), sendToContract() };
    for ( bool const fixed : { true, false } ) {
        activatePatches( fixed );
        HistoricState replay = m_chain.state().mutableHistoricState();
        EnvInfo const envInfo = m_chain.envInfo();
        replay.execute( envInfo, m_chainParams, transactions[0], Permanence::Uncommitted );
        BOOST_CHECK_EQUAL( replay.addressInUse( m_contract ), !fixed );

        replay.execute( envInfo, m_chainParams, transactions[1], Permanence::Uncommitted );
        BOOST_CHECK_EQUAL( replay.balance( m_contract ), 11 );
        BOOST_CHECK( replay.code( m_contract ).empty() );
    }
}
#endif  // HISTORIC_STATE

#endif  // FAIR

BOOST_AUTO_TEST_SUITE_END()
