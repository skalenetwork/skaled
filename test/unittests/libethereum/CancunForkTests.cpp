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
/** @file CancunForkTests.cpp
 * @date 2026
 * Cancun fork unit tests: EIP-1153 transient storage, EIP-5656 MCOPY, EIP-6780 SELFDESTRUCT,
 * EIP-4844 BLOBHASH, blob transactions and blob gas header fields, EIP-4788
 * parentBeaconBlockRoot and EIP-7516 BLOBBASEFEE.
 */

#include <libethashseal/GenesisInfo.h>
#include <libethcore/BlockHeader.h>
#include <libethcore/CommonJS.h>
#include <libethcore/Exceptions.h>
#include <libethereum/ChainParams.h>
#include <libethereum/ExtVM.h>
#include <libethereum/LastBlockHashesFace.h>
#include <libethereum/SchainPatch.h>
#include <libethereum/Transaction.h>
#include <libevm/LegacyVM.h>
#include <libskale/State.h>
#ifdef HISTORIC_STATE
#include <libhistoric/HistoricState.h>
#endif
#include <libweb3jsonrpc/JsonHelper.h>
#include <test/tools/libtesteth/TestOutputHelper.h>
#include <boost/test/unit_test.hpp>

using namespace dev;
using namespace dev::eth;
using namespace dev::test;
using skale::Permanence;
using skale::State;

namespace {

struct PatchableChainParams : public ChainParams {
    using ChainParams::ChainParams;
    void setPatchTimestamp( SchainPatchEnum _patch, time_t _timestamp ) {
        sChain._patchTimestamps[static_cast< size_t >( _patch )] = _timestamp;
    }
};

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

// Activates the forks up to Shanghai, and Cancun if _cancun, from timestamp 1 and installs _cp as
// the SchainPatch parameters, which is where makeEvmSchedule() and the header encoding read
// activation from.
void activateForks( PatchableChainParams& _cp, bool _cancun ) {
    for ( SchainPatchEnum const patch :
        { SchainPatchEnum::BerlinForkPatch, SchainPatchEnum::LondonForkPatch,
            SchainPatchEnum::ShanghaiForkPatch } )
        _cp.setPatchTimestamp( patch, 1 );
    if ( _cancun )
        _cp.setPatchTimestamp( SchainPatchEnum::CancunForkPatch, 1 );
    SchainPatch::init( _cp );
    SchainPatch::useLatestBlockTimestamp( 1 );
}

EVMSchedule shanghaiSchedule() {
    return ShanghaiForkPatch::makeSchedule( LondonForkPatch::makeSchedule(
        BerlinForkPatch::makeSchedule( IstanbulSchedule ) ) );
}

// MSTORE(0, top of stack) RETURN(0, 32)
bytes const c_returnTop = fromHex( "60005260206000f3" );

class CancunVMFixture : public TestOutputHelperFixture {
public:
    // ExtVM requires the executing account to exist; it keeps a zero balance.
    CancunVMFixture() { state.incNonce( address ); }

    // Runs _code in a contract frame with the forks up to Shanghai, and optionally Cancun, active
    // and returns its 32-byte output as a number.
    u256 run( bool _cancun, bytes const& _code, bool _staticCall = false,
        OnOpFunc const& _onOp = OnOpFunc{} ) {
        PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
        activateForks( cp, _cancun );
        BlockHeader header;
        header.setNumber( 1 );
        header.setGasLimit( 0x7fffffffffffffff );
        header.setTimestamp( 1 );
        EnvInfo const envInfo{ header, lastBlockHashes, 1, 0, cp.getChainId() };
        ExtVM extVm( state, envInfo, cp, address, address, address, 0, 1, bytesConstRef(),
            ref( _code ), sha3( _code ), 0, 0, false, _staticCall );
        u256 gas = 1000000;
        LegacyVM vm;
        return fromBigEndian< u256 >( vm.exec( gas, extVm, _onOp ).toBytes() );
    }

    // Gas charged by the first _instruction that _code executes under Cancun.
    bigint cost( bytes const& _code, Instruction _instruction ) {
        bigint result = -1;
        run( true, _code, false,
            [&result, _instruction]( uint64_t, uint64_t, Instruction _executed, bigint,
                bigint _gasCost, bigint, VMFace const*, ExtVMFace const* ) {
                if ( _executed == _instruction && result < 0 )
                    result = _gasCost;
            } );
        return result;
    }

    SchainPatchGuard guard;
    LastBlockHashes lastBlockHashes;
    Address address{ KeyPair::create().address() };
    State state = State( 0 ).createStateCopyAndClearCaches();
};

template < class S >
S emptyState();

template <>
State emptyState< State >() {
    return State( 0 ).createStateCopyAndClearCaches();
}

#ifdef HISTORIC_STATE
template <>
HistoricState emptyState< HistoricState >() {
    return HistoricState(
        0, -1, { OverlayDB(), nullptr }, { OverlayDB(), nullptr }, skale::BaseState::Empty );
}
#endif

// Executes signed transactions against one state, keeping the changes of each.
template < class S >
class CancunTransactionFixture : public TestOutputHelperFixture {
public:
    CancunTransactionFixture() { activateForks( m_chainParams, true ); }

    void deactivateCancun() {
        m_chainParams.setPatchTimestamp( SchainPatchEnum::CancunForkPatch, 0 );
        SchainPatch::init( m_chainParams );
    }

    void setCode( Address const& _address, bytes const& _code ) {
        state.setCode( _address, bytes( _code ), 0 );
    }

    ExecutionResult call( Address const& _to, bytes const& _data = {} ) {
        return execute( Transaction( 0, 0, 1000000, _to, _data, m_nonce++ ) );
    }

    ExecutionResult create( bytes const& _init ) {
        return execute( Transaction( 0, 0, 1000000, _init, m_nonce++ ) );
    }

    SchainPatchGuard guard;
    S state = emptyState< S >();
    Address beneficiary{ KeyPair::create().address() };

private:
    ExecutionResult execute( Transaction _tx ) {
        _tx.forceChainId( m_chainParams.getChainId() );
#ifndef FAIR
        _tx.ignoreExternalGas();  // as eth_estimateGas does; there is no PoW to check
#endif
        _tx.sign( m_sender.secret() );
        BlockHeader header;
        header.setNumber( 1 );
        header.setGasLimit( 10000000 );
        header.setTimestamp( 1 );
        header.setBaseFeePerGas( 0 );  // the transactions pay gas price 0
        header.setAuthor( KeyPair::create().address() );
        EnvInfo const envInfo{ header, m_lastBlockHashes, 1, 0, m_chainParams.getChainId() };
        ExecutionResult const result =
            state.execute( envInfo, m_chainParams, _tx, Permanence::Uncommitted ).first;
        BOOST_REQUIRE( result.excepted == TransactionException::None );
        return result;
    }

    PatchableChainParams m_chainParams{ genesisInfo( Network::ConstantinopleTest ) };
    LastBlockHashes m_lastBlockHashes;
    KeyPair m_sender{ KeyPair::create() };
    u256 m_nonce = 0;
};

// A contract that sets transient slot 0 to 1, calls itself, and then stores transient slot 0 in
// storage slot 0. The inner call sets transient slot 0 to 2 and then reverts or stops.
bytes selfCallingContract( bool _innerReverts ) {
    return fromHex( "36601e57"                      // JUMPI(inner, CALLDATASIZE)
                    "600160005d"                    // TSTORE(0, 1)
                    "60006000600160006000305af150"  // CALL(GAS, ADDRESS, 0, 0, 1, 0, 0)
                    "60005c60005500"                // SSTORE(0, TLOAD(0)) STOP
                    "5b600260005d" ) +              // inner: TSTORE(0, 2)
           fromHex( _innerReverts ? "60006000fd" : "00" );  // REVERT(0, 0) or STOP
}

// A contract that CREATEs a contract with the runtime code CALLER SELFDESTRUCT, calls it if
// _callCreated and stores its address in storage slot 0.
bytes factoryContract( bool _callCreated ) {
    bytes code = fromHex( "6a6133ff6000526002601ef3600052"  // MSTORE(0, initcode returning 0x33ff)
                          "600b60156000f0" );               // CREATE(0, 21, 11)
    if ( _callCreated )
        code += fromHex( "60006000600060006000855af150" );  // CALL(GAS, created, 0, 0, 0, 0, 0)
    return code + fromHex( "60005500" );                     // SSTORE(0, created) STOP
}

// A contract that runs _target's code with _callOpcode (CALL or DELEGATECALL) and then stores
// transient slot 0 in storage slot 0.
bytes callingContract( Instruction _callOpcode, Address const& _target ) {
    bytes code = fromHex( "6000600060006000" );  // no output and no input
    if ( _callOpcode == Instruction::CALL )
        code += fromHex( "6000" );  // no value
    return code + bytes{ 0x73 } + _target.asBytes() +
           bytes{ 0x5a, static_cast< uint8_t >( _callOpcode ), 0x50 } +  // GAS, the call, POP
           fromHex( "60005c60005500" );  // SSTORE(0, TLOAD(0)) STOP
}

BlockHeader makeHeader( int64_t _timestamp, bool _parisSeal = true ) {
    BlockHeader header;
    header.setParentHash( h256( 1 ) );
    header.setAuthor( Address( 2 ) );
    header.setNumber( 42 );
    header.setGasLimit( 1000000 );
    header.setGasUsed( 21000 );
    header.setTimestamp( _timestamp );
    header.setBaseFeePerGas( 7 );
    if ( _parisSeal ) {
        header.setPrevRandao( h256( 0xbeef ) );
        header.setSeal( 1, Nonce( 0 ) );
    }
    return header;
}

bytes encode( BlockHeader const& _header ) {
    RLPStream stream;
    _header.streamRLP( stream, WithSeal );
    return stream.out();
}

size_t fieldCount( BlockHeader const& _header ) {
    bytes const encoded = encode( _header );
    return RLP( encoded ).itemCount();
}

// _encoded with item _index replaced by the RLP of _value.
template < class T >
bytes withItem( bytes const& _encoded, size_t _index, T const& _value ) {
    RLP const rlp( _encoded );
    RLPStream stream( rlp.itemCount() );
    for ( size_t i = 0; i < rlp.itemCount(); ++i ) {
        if ( i == _index )
            stream << _value;
        else
            stream.appendRaw( rlp[i].data() );
    }
    return stream.out();
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE( CancunForkTests, TestOutputHelperFixture )

BOOST_AUTO_TEST_CASE( patchNameMapsBothWays ) {
    BOOST_REQUIRE( getEnumForPatchName( "CancunForkPatch" ) == SchainPatchEnum::CancunForkPatch );
    BOOST_REQUIRE_EQUAL(
        getPatchNameForEnum( SchainPatchEnum::CancunForkPatch ), "CancunForkPatch" );
}

BOOST_AUTO_TEST_CASE( scheduleFollowsCommittedBlockTimestamp ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    cp.setPatchTimestamp( SchainPatchEnum::CancunForkPatch, 100 );
    SchainPatch::init( cp );

    EVMSchedule const before = cp.makeEvmSchedule( 99, 1 );
    BOOST_REQUIRE( !before.haveTransientStorage );
    BOOST_REQUIRE( !before.haveBlobHash );
    BOOST_REQUIRE( !before.haveMcopy );
    BOOST_REQUIRE( !before.eip6780Mode );
    BOOST_REQUIRE( !before.haveBlobBaseFee );

    EVMSchedule const after = cp.makeEvmSchedule( 100, 1 );
    BOOST_REQUIRE( after.haveTransientStorage );
    BOOST_REQUIRE( after.haveBlobHash );
    BOOST_REQUIRE( after.haveMcopy );
    BOOST_REQUIRE( after.eip6780Mode );
    BOOST_REQUIRE( after.haveBlobBaseFee );
}

BOOST_AUTO_TEST_CASE( cancunKeepsShanghaiRules ) {
    EVMSchedule const shanghai = shanghaiSchedule();
    EVMSchedule const cancun = CancunForkPatch::makeSchedule( shanghai );
    BOOST_REQUIRE( cancun.warmCoinbase );
    BOOST_REQUIRE( cancun.havePush0 );
    BOOST_REQUIRE_EQUAL( cancun.maxInitcodeSize, shanghai.maxInitcodeSize );
    BOOST_REQUIRE_EQUAL( cancun.initcodeWordGas, shanghai.initcodeWordGas );
}

// EIP-4844: SKALE has no blob data availability, so blob transactions stay invalid.
BOOST_AUTO_TEST_CASE( blobTransactionIsRejected ) {
    RLPStream body( 14 );
    body << 1 << 0 << 0 << 1 << 21000 << Address( 1 ) << 0 << bytes();
    body.appendList( 0 );
    body << 1;
    body.appendList( 1 ) << h256( u256( 1 ) << 248 );
    body << 0 << 1 << 1;
    BOOST_REQUIRE_THROW( Transaction( bytes{ 0x03 } + body.out(), CheckTransaction::None, false,
                             true, true, true
#ifdef BITE
                             ,
                             false
#endif
                             ),
        InvalidTransactionFormat );
}

// A reverted frame rolls the transient state back to its savepoint, undoing only what it added.
BOOST_AUTO_TEST_CASE( transientStateRollsBackToSavepoint ) {
    Address const contract{ KeyPair::create().address() };
    TransientState transient;
    transient.storage.store( contract, 1, 5 );
    TransientState::Savepoint const outer = transient.savepoint();
    transient.storage.store( contract, 1, 6 );
    transient.createdContracts.insert( contract );
    TransientState::Savepoint const inner = transient.savepoint();
    transient.storage.store( contract, 2, 7 );

    transient.rollback( inner );
    BOOST_REQUIRE_EQUAL( transient.storage.load( contract, 1 ), 6 );
    BOOST_REQUIRE_EQUAL( transient.storage.load( contract, 2 ), 0 );
    BOOST_REQUIRE( transient.createdContracts.count( contract ) );

    transient.rollback( outer );
    BOOST_REQUIRE_EQUAL( transient.storage.load( contract, 1 ), 5 );
    BOOST_REQUIRE( transient.createdContracts.empty() );
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE( CancunForkVMTests, CancunVMFixture )

BOOST_AUTO_TEST_CASE( opcodesAreInvalidBeforeCancun ) {
    for ( char const* const code : { "60015c", "600160015d", "6000600060005e" } )
#ifdef FAIR
        BOOST_REQUIRE_THROW( run( false, fromHex( code ) ), UnsupportedDencunOpcode );
#else
        BOOST_REQUIRE_THROW( run( false, fromHex( code ) ), BadInstruction );
#endif
    BOOST_REQUIRE_THROW( run( false, fromHex( "600049" ) ), BadInstruction );
    BOOST_REQUIRE_THROW( run( false, fromHex( "4a" ) ), BadInstruction );
}

// EIP-1153
BOOST_AUTO_TEST_CASE( transientStorageIsReadBack ) {
    BOOST_REQUIRE_EQUAL( run( true, fromHex( "602a60015d60015c" ) + c_returnTop ), 42 );
    BOOST_REQUIRE_EQUAL( run( true, fromHex( "602a60015d60025c" ) + c_returnTop ), 0 );
    // It is separate from persistent storage
    BOOST_REQUIRE_EQUAL( run( true, fromHex( "602a60015d600154" ) + c_returnTop ), 0 );
}

BOOST_AUTO_TEST_CASE( transientStorageCostsWarmAccess ) {
    BOOST_REQUIRE_EQUAL( cost( fromHex( "60015c00" ), Instruction::TLOAD ), 100 );
    BOOST_REQUIRE_EQUAL( cost( fromHex( "602a60015d00" ), Instruction::TSTORE ), 100 );
}

BOOST_AUTO_TEST_CASE( tstoreIsDisallowedInStaticCall ) {
    BOOST_REQUIRE_THROW( run( true, fromHex( "602a60015d" ), true ), DisallowedStateChange );
    BOOST_REQUIRE_EQUAL( run( true, fromHex( "60015c" ) + c_returnTop, true ), 0 );
}

// EIP-5656: the regions may overlap, the copy behaves as if through a buffer.
BOOST_AUTO_TEST_CASE( mcopyCopiesOverlappingRegions ) {
    bytes const word =
        fromHex( "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f" );
    bytes const store = bytes{ 0x7f } + word + fromHex( "600052" );  // MSTORE(0, word)
    // MCOPY(1, 0, 32) MLOAD(1)
    BOOST_REQUIRE_EQUAL( run( true, store + fromHex( "602060006001" "5e" "600151" ) + c_returnTop ),
        fromBigEndian< u256 >( word ) );
    // MCOPY(0, 1, 31) MLOAD(0)
    bytes shiftedLeft( word.begin() + 1, word.end() );
    shiftedLeft.push_back( 0x1f );
    BOOST_REQUIRE_EQUAL( run( true, store + fromHex( "601f60016000" "5e" "600051" ) + c_returnTop ),
        fromBigEndian< u256 >( shiftedLeft ) );
}

BOOST_AUTO_TEST_CASE( mcopyCharges ) {
    // MSTORE(0, 0) MCOPY(1, 0, 32): 3 + 3 per word + memory expansion from one word to two (3)
    BOOST_REQUIRE_EQUAL(
        cost( fromHex( "6000600052" "602060006001" "5e00" ), Instruction::MCOPY ), 9 );
    // No copy and no memory expansion for zero length, whatever the offsets
    BOOST_REQUIRE_EQUAL(
        cost( fromHex( "6000" "7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                       "7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                       "5e00" ),
            Instruction::MCOPY ),
        3 );
}

// EIP-5656: reading past the end of memory expands it, as writing does.
BOOST_AUTO_TEST_CASE( mcopyExpandsMemoryForSource ) {
    // MSTORE(0, 0xff) MCOPY(0, 32, 32): one word of memory, the source is the second word
    bytes const copy = fromHex( "60ff600052" "602060206000" "5e" );
    BOOST_REQUIRE_EQUAL( cost( copy + bytes{ 0x00 }, Instruction::MCOPY ), 9 );
    BOOST_REQUIRE_EQUAL( run( true, copy + fromHex( "59" ) + c_returnTop ), 64 );      // MSIZE
    BOOST_REQUIRE_EQUAL( run( true, copy + fromHex( "600051" ) + c_returnTop ), 0 );  // MLOAD(0)
}

BOOST_AUTO_TEST_CASE( mcopyOfHugeLengthRunsOutOfGas ) {
    // MCOPY(0, 0, 2^256 - 1) and MCOPY(0, 0, 2^32 - 1), whose cost fits in 63 bits
    BOOST_REQUIRE_THROW(
        run( true, fromHex( "7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                            "60006000" "5e" ) ),
        OutOfGas );
    BOOST_REQUIRE_THROW( run( true, fromHex( "63ffffffff" "60006000" "5e" ) ), OutOfGas );
}

// EIP-4844: blob transactions are rejected, so there is never a versioned hash.
BOOST_AUTO_TEST_CASE( blobHashIsZero ) {
    BOOST_REQUIRE_EQUAL( run( true, fromHex( "600049" ) + c_returnTop ), 0 );
    BOOST_REQUIRE_EQUAL( cost( fromHex( "60004900" ), Instruction::BLOBHASH ), 3 );
}

// EIP-7516: excessBlobGas is always 0, so the blob base fee is the minimum.
BOOST_AUTO_TEST_CASE( blobBaseFeeIsMinimum ) {
    BOOST_REQUIRE_EQUAL( run( true, fromHex( "4a" ) + c_returnTop ), 1 );
    BOOST_REQUIRE_EQUAL( cost( fromHex( "4a00" ), Instruction::BLOBBASEFEE ), 2 );
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE( CancunForkTransactionTests, CancunTransactionFixture< State > )

// EIP-1153: transient storage is discarded at the end of the transaction.
BOOST_AUTO_TEST_CASE( transientStorageEndsWithTransaction ) {
    Address const contract{ KeyPair::create().address() };
    // With calldata TSTORE(0, 7), otherwise SSTORE(0, TLOAD(0))
    setCode( contract, fromHex( "3615600b57600760005d005b60005c60005500" ) );
    call( contract, bytes{ 1 } );
    call( contract );
    BOOST_REQUIRE_EQUAL( state.storage( contract, 0 ), 0 );
}

// EIP-1153: a reverted frame's transient writes are undone, a successful frame's are kept.
BOOST_AUTO_TEST_CASE( transientStorageFollowsFrameReverts ) {
    Address const reverting{ KeyPair::create().address() };
    Address const succeeding{ KeyPair::create().address() };
    setCode( reverting, selfCallingContract( true ) );
    setCode( succeeding, selfCallingContract( false ) );
    call( reverting );
    call( succeeding );
    BOOST_REQUIRE_EQUAL( state.storage( reverting, 0 ), 1 );
    BOOST_REQUIRE_EQUAL( state.storage( succeeding, 0 ), 2 );
}

// EIP-1153: transient storage belongs to the account whose storage the frame uses, so code run
// with DELEGATECALL writes its caller's transient storage and code run with CALL writes its own.
BOOST_AUTO_TEST_CASE( transientStorageFollowsStorageOwner ) {
    Address const library{ KeyPair::create().address() };
    Address const delegating{ KeyPair::create().address() };
    Address const calling{ KeyPair::create().address() };
    setCode( library, fromHex( "600760005d00" ) );  // TSTORE(0, 7) STOP
    setCode( delegating, callingContract( Instruction::DELEGATECALL, library ) );
    setCode( calling, callingContract( Instruction::CALL, library ) );
    call( delegating );
    call( calling );
    BOOST_REQUIRE_EQUAL( state.storage( delegating, 0 ), 7 );
    BOOST_REQUIRE_EQUAL( state.storage( calling, 0 ), 0 );
}

// EIP-6780: the contract of a creation transaction is created in that transaction, so a
// SELFDESTRUCT in its initcode deletes it.
BOOST_AUTO_TEST_CASE( selfdestructInCreationTransactionDeletesContract ) {
    Address const created =
        create( bytes{ 0x73 } + beneficiary.asBytes() + bytes{ 0xff } ).newAddress;
    BOOST_REQUIRE( created != Address() );
#ifndef FAIR
    // a contract that is kept has nonce 1
    BOOST_REQUIRE_EQUAL( state.getNonce( created ), 0 );
#endif
}

// EIP-6780: a contract that existed before the transaction only sends its balance away.
BOOST_AUTO_TEST_CASE( selfdestructKeepsExistingContract ) {
    Address const contract{ KeyPair::create().address() };
    bytes const code = bytes{ 0x73 } + beneficiary.asBytes() + bytes{ 0xff };
    setCode( contract, code );
    state.setStorage( contract, 1, 5 );
    state.addBalance( contract, 1000 );
    call( contract );
    BOOST_REQUIRE( state.code( contract ) == code );
    BOOST_REQUIRE_EQUAL( state.storage( contract, 1 ), 5 );
    BOOST_REQUIRE_EQUAL( state.balance( contract ), 0 );
    BOOST_REQUIRE_EQUAL( state.balance( beneficiary ), 1000 );
}

// EIP-6780: with itself as the beneficiary, such a contract keeps its balance.
BOOST_AUTO_TEST_CASE( selfdestructToSelfKeepsBalance ) {
    Address const contract{ KeyPair::create().address() };
    setCode( contract, fromHex( "30ff" ) );  // SELFDESTRUCT(ADDRESS)
    state.addBalance( contract, 1000 );
    call( contract );
    BOOST_REQUIRE( state.addressHasCode( contract ) );
    BOOST_REQUIRE_EQUAL( state.balance( contract ), 1000 );
}

// EIP-6780: a contract created in the same transaction is still deleted, one created in an
// earlier transaction is not.
BOOST_AUTO_TEST_CASE( selfdestructDeletesOnlyContractCreatedInTransaction ) {
    Address const factory{ KeyPair::create().address() };
    setCode( factory, factoryContract( false ) );
    call( factory );
    Address const earlier = asAddress( state.storage( factory, 0 ) );
    BOOST_REQUIRE( state.code( earlier ) == fromHex( "33ff" ) );
    call( earlier );
    BOOST_REQUIRE( state.code( earlier ) == fromHex( "33ff" ) );

    Address const destroyingFactory{ KeyPair::create().address() };
    setCode( destroyingFactory, factoryContract( true ) );
    call( destroyingFactory );
    Address const sameTransaction = asAddress( state.storage( destroyingFactory, 0 ) );
    BOOST_REQUIRE( sameTransaction != Address() );
#ifndef FAIR
    BOOST_REQUIRE( !state.addressHasCode( sameTransaction ) );
#endif
}

// Before Cancun SELFDESTRUCT burns a self-beneficiary's balance and deletes the contract.
BOOST_AUTO_TEST_CASE( selfdestructBeforeCancunDeletesExistingContract ) {
    deactivateCancun();
    Address const contract{ KeyPair::create().address() };
    setCode( contract, fromHex( "30ff" ) );  // SELFDESTRUCT(ADDRESS)
    state.addBalance( contract, 1000 );
    call( contract );
    BOOST_REQUIRE_EQUAL( state.balance( contract ), 0 );
#ifndef FAIR
    BOOST_REQUIRE( !state.addressHasCode( contract ) );
#endif
}

BOOST_AUTO_TEST_SUITE_END()

#ifdef HISTORIC_STATE

// Historic execution, which serves debug_trace* and eth_call at past blocks, shares the transient
// state between frames as live execution does.
BOOST_FIXTURE_TEST_SUITE( CancunForkHistoricTests, CancunTransactionFixture< HistoricState > )

BOOST_AUTO_TEST_CASE( transientStorageFollowsFrameReverts ) {
    Address const reverting{ KeyPair::create().address() };
    Address const succeeding{ KeyPair::create().address() };
    setCode( reverting, selfCallingContract( true ) );
    setCode( succeeding, selfCallingContract( false ) );
    call( reverting );
    call( succeeding );
    BOOST_REQUIRE_EQUAL( state.storage( reverting, 0 ), 1 );
    BOOST_REQUIRE_EQUAL( state.storage( succeeding, 0 ), 2 );
}

BOOST_AUTO_TEST_CASE( selfdestructDeletesOnlyContractCreatedInTransaction ) {
    Address const factory{ KeyPair::create().address() };
    setCode( factory, factoryContract( false ) );
    call( factory );
    Address const earlier = asAddress( state.storage( factory, 0 ) );
    call( earlier );
    BOOST_REQUIRE( state.code( earlier ) == fromHex( "33ff" ) );

    Address const destroyingFactory{ KeyPair::create().address() };
    setCode( destroyingFactory, factoryContract( true ) );
    call( destroyingFactory );
    Address const sameTransaction = asAddress( state.storage( destroyingFactory, 0 ) );
    BOOST_REQUIRE( sameTransaction != Address() );
#ifndef FAIR
    BOOST_REQUIRE( !state.addressHasCode( sameTransaction ) );
#endif
}

BOOST_AUTO_TEST_SUITE_END()

#endif  // HISTORIC_STATE

BOOST_FIXTURE_TEST_SUITE( CancunForkHeaderTests, TestOutputHelperFixture )

// The header gains blobGasUsed, excessBlobGas and parentBeaconBlockRoot after withdrawalsRoot,
// Ethereum's 20-field layout, all at their zero values.
BOOST_AUTO_TEST_CASE( headerCarriesZeroCancunFields ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    activateForks( cp, true );
    BlockHeader const header = makeHeader( 100 );
    BOOST_REQUIRE( header.hasCancunFields() );

    bytes const encoded = encode( header );
    RLP const rlp( encoded );
    BOOST_REQUIRE_EQUAL( rlp.itemCount(), 20u );
    BOOST_REQUIRE_EQUAL( rlp[16].toHash< h256 >( RLP::VeryStrict ), EmptyTrie );
    BOOST_REQUIRE_EQUAL( rlp[17].toInt< u256 >(), 0 );
    BOOST_REQUIRE_EQUAL( rlp[18].toInt< u256 >(), 0 );
    BOOST_REQUIRE_EQUAL( rlp[19].toHash< h256 >( RLP::VeryStrict ), h256() );
    BOOST_REQUIRE_EQUAL( header.hash(), sha3( encoded ) );

    BlockHeader const decoded( encoded, HeaderData );
    BOOST_REQUIRE( decoded == header );
    BOOST_REQUIRE_EQUAL( decoded.hash(), header.hash() );
    BOOST_REQUIRE( encode( decoded ) == encoded );
}

BOOST_AUTO_TEST_CASE( headerLayoutFollowsActivation ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    activateForks( cp, false );
    cp.setPatchTimestamp( SchainPatchEnum::CancunForkPatch, 100 );
    SchainPatch::init( cp );

    BOOST_REQUIRE( !makeHeader( 99 ).hasCancunFields() );
    BOOST_REQUIRE_EQUAL( fieldCount( makeHeader( 99 ) ), 17u );
    BOOST_REQUIRE( makeHeader( 100 ).hasCancunFields() );
    BOOST_REQUIRE_EQUAL( fieldCount( makeHeader( 100 ) ), 20u );

    // Like withdrawalsRoot, the Cancun fields need the Paris seal
    BOOST_REQUIRE( !makeHeader( 100, false ).hasCancunFields() );
    BOOST_REQUIRE_EQUAL( fieldCount( makeHeader( 100, false ) ), 14u );
}

// The Cancun fields follow withdrawalsRoot, so Cancun without Shanghai keeps the London layout.
BOOST_AUTO_TEST_CASE( cancunFieldsNeedWithdrawalsRoot ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    cp.setPatchTimestamp( SchainPatchEnum::LondonForkPatch, 1 );
    cp.setPatchTimestamp( SchainPatchEnum::CancunForkPatch, 1 );
    SchainPatch::init( cp );
    BOOST_REQUIRE( !makeHeader( 100 ).hasCancunFields() );
    BOOST_REQUIRE_EQUAL( fieldCount( makeHeader( 100 ) ), 16u );
}

// The fields are not stored, so only their zero values keep the decoded header's hash.
BOOST_AUTO_TEST_CASE( nonZeroCancunFieldsAreRejected ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    activateForks( cp, true );
    bytes const encoded = encode( makeHeader( 100 ) );
    BOOST_REQUIRE_THROW(
        BlockHeader( withItem( encoded, 17, u256( 1 ) ), HeaderData ), InvalidBlockFormat );
    BOOST_REQUIRE_THROW(
        BlockHeader( withItem( encoded, 18, u256( 1 ) ), HeaderData ), InvalidBlockFormat );
    BOOST_REQUIRE_THROW(
        BlockHeader( withItem( encoded, 19, h256( 1 ) ), HeaderData ), InvalidBlockFormat );
}

BOOST_AUTO_TEST_CASE( headerWithWrongFieldCountIsRejected ) {
    SchainPatchGuard guard;
    PatchableChainParams shanghai( genesisInfo( Network::ConstantinopleTest ) );
    activateForks( shanghai, false );
    bytes const shanghaiShaped = encode( makeHeader( 100 ) );

    PatchableChainParams cancun( genesisInfo( Network::ConstantinopleTest ) );
    activateForks( cancun, true );
    bytes const cancunShaped = encode( makeHeader( 100 ) );
    BOOST_REQUIRE_THROW( BlockHeader( shanghaiShaped, HeaderData ), InvalidBlockFormat );

    SchainPatch::init( shanghai );
    BOOST_REQUIRE_THROW( BlockHeader( cancunShaped, HeaderData ), InvalidBlockFormat );
}

BOOST_AUTO_TEST_CASE( blockJsonHasCancunFields ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    activateForks( cp, false );
    cp.setPatchTimestamp( SchainPatchEnum::CancunForkPatch, 100 );
    SchainPatch::init( cp );

    Json::Value const cancun = toJson( makeHeader( 100 ) );
    BOOST_REQUIRE_EQUAL( cancun["blobGasUsed"].asString(), "0x0" );
    BOOST_REQUIRE_EQUAL( cancun["excessBlobGas"].asString(), "0x0" );
    BOOST_REQUIRE_EQUAL( cancun["parentBeaconBlockRoot"].asString(), toJS( h256() ) );

    Json::Value const shanghai = toJson( makeHeader( 99 ) );
    for ( char const* const field : { "blobGasUsed", "excessBlobGas", "parentBeaconBlockRoot" } )
        BOOST_REQUIRE( !shanghai.isMember( field ) );
}

BOOST_AUTO_TEST_SUITE_END()
