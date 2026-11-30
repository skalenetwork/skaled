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
/** @file ShanghaiForkTests.cpp
 * @date 2026
 * Shanghai fork unit tests: EIP-3651 warm COINBASE, EIP-3855 PUSH0, EIP-3860 initcode limit and
 * metering (with SKALE's 131072-byte limit), and the EIP-4895 withdrawalsRoot header field.
 */

#include <libdevcore/TrieCommon.h>
#include <libethashseal/GenesisInfo.h>
#include <libethcore/BlockHeader.h>
#include <libethcore/CommonJS.h>
#include <libethcore/Exceptions.h>
#include <libethcore/SealEngine.h>
#include <libethereum/BlockDetails.h>
#include <libethereum/ChainParams.h>
#include <libethereum/ExtVM.h>
#include <libethereum/LastBlockHashesFace.h>
#include <libethereum/SchainPatch.h>
#include <libethereum/Transaction.h>
#include <libevm/LegacyVM.h>
#include <libskale/State.h>
#include <libweb3jsonrpc/JsonHelper.h>
#include <test/tools/libtesteth/TestOutputHelper.h>
#include <boost/test/unit_test.hpp>

#include <limits>

using namespace dev;
using namespace dev::eth;
using namespace dev::test;
using skale::Permanence;
using skale::State;

namespace {

// EIP-3860 defines MAX_INITCODE_SIZE = 2 * MAX_CODE_SIZE. SKALE's code size limit is 64 KiB.
constexpr unsigned c_skaleMaxInitcodeSize = 2 * 64 * 1024;
// The EIP's own value, from Ethereum's 24 KiB code size limit.
constexpr unsigned c_ethereumMaxInitcodeSize = 2 * 24576;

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

// Activates the given patches in _cp from timestamp 1 and installs _cp as the SchainPatch
// parameters, which is where makeEvmSchedule() and the header encoding read activation from.
void activatePatches(
    PatchableChainParams& _cp, std::initializer_list< SchainPatchEnum > _patches ) {
    for ( SchainPatchEnum const patch : _patches )
        _cp.setPatchTimestamp( patch, 1 );
    SchainPatch::init( _cp );
    SchainPatch::useLatestBlockTimestamp( 1 );
}

// Berlin supplies the EIP-2929 access sets that warm COINBASE builds on.
void activateBerlin( PatchableChainParams& _cp, bool _shanghai ) {
    activatePatches( _cp, { SchainPatchEnum::BerlinForkPatch } );
    if ( _shanghai )
        activatePatches( _cp, { SchainPatchEnum::ShanghaiForkPatch } );
}

EVMSchedule londonSchedule() {
    return LondonForkPatch::makeSchedule( BerlinForkPatch::makeSchedule( IstanbulSchedule ) );
}

// A non-genesis header. With _parisSeal it has the two-field seal (prevRandao, nonce) that SKALE
// produces for a block whose parent is post-Paris; without it, it is a pre-Paris header.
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

bytes encode( BlockHeader const& _header, IncludeSeal _seal = WithSeal ) {
    RLPStream stream;
    _header.streamRLP( stream, _seal );
    return stream.out();
}

size_t fieldCount( BlockHeader const& _header ) {
    bytes const encoded = encode( _header );
    return RLP( encoded ).itemCount();
}

// Bytecode that runs CREATE or CREATE2 over _initcodeSize zero bytes of fresh memory (zero
// initcode is STOP, deploying empty code) and returns the resulting address.
bytes createCode( Instruction _create, unsigned _initcodeSize ) {
    bytes code;
    if ( _create == Instruction::CREATE2 )
        code += bytes{ 0x60, 0x01 };  // PUSH1 salt
    code += bytes{ 0x62, static_cast< uint8_t >( _initcodeSize >> 16 ),
        static_cast< uint8_t >( _initcodeSize >> 8 ),
        static_cast< uint8_t >( _initcodeSize ) };  // PUSH3 size
    // PUSH1 0 (offset), PUSH1 0 (value), CREATE/CREATE2
    code += bytes{ 0x60, 0x00, 0x60, 0x00, static_cast< uint8_t >( _create ) };
    code += fromHex( "60005260206000f3" );  // MSTORE(0, address) RETURN(0, 32)
    return code;
}

class ShanghaiVMFixture : public TestOutputHelperFixture {
public:
    // ExtVM requires the executing account to exist; it keeps a zero balance.
    ShanghaiVMFixture() { state.incNonce( address ); }

    // Runs _code in a contract frame with Berlin, and optionally Shanghai, active.
    u256 run( bool _shanghai, bytes const& _code, OnOpFunc const& _onOp = OnOpFunc{} ) {
        PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
        activateBerlin( cp, _shanghai );
        BlockHeader header;
        header.setNumber( 1 );
        header.setGasLimit( 0x7fffffffffffffff );
        header.setTimestamp( 1 );
        EnvInfo const envInfo{ header, lastBlockHashes, 1, 0, cp.getChainId() };
        ExtVM extVm( state, envInfo, cp, address, address, address, 0, 1, bytesConstRef(),
            ref( _code ), sha3( _code ), 0, 0, false, false );
        u256 gas = 10000000;
        LegacyVM vm;
        return fromBigEndian< u256 >( vm.exec( gas, extVm, _onOp ).toBytes() );
    }

    // Gas charged by the CREATE/CREATE2 instruction itself (before the child frame runs).
    bigint createCost( bool _shanghai, Instruction _create, unsigned _initcodeSize ) {
        bigint cost = 0;
        run( _shanghai, createCode( _create, _initcodeSize ),
            [&cost, _create]( uint64_t, uint64_t, Instruction _instr, bigint, bigint _gasCost,
                bigint, VMFace const*, ExtVMFace const* ) {
                if ( _instr == _create )
                    cost = _gasCost;
            } );
        return cost;
    }

    SchainPatchGuard guard;
    LastBlockHashes lastBlockHashes;
    Address address{ KeyPair::create().address() };
    State state = State( 0 ).createStateCopyAndClearCaches();
};

// Executes a transaction that calls a contract doing BALANCE(COINBASE) and returns the gas that
// BALANCE cost: 100 if COINBASE was already warm, 2600 if it was cold.
bigint coinbaseBalanceCost( bool _shanghai ) {
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    activateBerlin( cp, _shanghai );
    State state = State( 0 ).createStateCopyAndClearCaches();
    Address const sender = KeyPair::create().address();
    Address const contract = KeyPair::create().address();
    bytes const code = fromHex( "41315000" );  // COINBASE BALANCE POP STOP
    state.setCode( contract, bytes{ code }, 0 );

    BlockHeader header;
    header.setNumber( 1 );
    header.setGasLimit( 10000000 );
    header.setTimestamp( 1 );
    header.setBaseFeePerGas( 0 );  // FAIR pre-enables London; the transaction pays gasPrice 0
    header.setAuthor( KeyPair::create().address() );
    LastBlockHashes lastBlockHashes;
    EnvInfo const envInfo{ header, lastBlockHashes, 1, 0, cp.getChainId() };

    Transaction tx( 0, 0, 100000, contract, bytes(), 0 );
    tx.forceSender( sender );
    tx.forceChainId( cp.getChainId() );
#ifndef FAIR
    tx.ignoreExternalGas();  // as eth_estimateGas does; there is no PoW to check
#endif

    bigint gasBeforeBalance = 0;
    bigint gasAfterBalance = 0;
    OnOpFunc const onOp = [&gasBeforeBalance, &gasAfterBalance]( uint64_t, uint64_t,
                              Instruction _instr, bigint, bigint, bigint _gas, VMFace const*,
                              ExtVMFace const* ) {
        if ( _instr == Instruction::BALANCE )
            gasBeforeBalance = _gas;
        else if ( gasBeforeBalance != 0 && gasAfterBalance == 0 )
            gasAfterBalance = _gas;
    };
    ExecutionResult const result =
        state.execute( envInfo, cp, tx, Permanence::Reverted, onOp ).first;
    BOOST_REQUIRE( result.excepted == TransactionException::None );
    return gasBeforeBalance - gasAfterBalance;
}

}  // namespace

BOOST_FIXTURE_TEST_SUITE( ShanghaiForkTests, TestOutputHelperFixture )

BOOST_AUTO_TEST_CASE( patchNameMapsBothWays ) {
    BOOST_REQUIRE(
        getEnumForPatchName( "ShanghaiForkPatch" ) == SchainPatchEnum::ShanghaiForkPatch );
    BOOST_REQUIRE_EQUAL(
        getPatchNameForEnum( SchainPatchEnum::ShanghaiForkPatch ), "ShanghaiForkPatch" );
}

BOOST_AUTO_TEST_CASE( scheduleValues ) {
    EVMSchedule const before = londonSchedule();
    BOOST_REQUIRE( !before.warmCoinbase );
    BOOST_REQUIRE_EQUAL( before.initcodeWordGas, 0u );
    BOOST_REQUIRE_EQUAL( before.maxInitcodeSize, std::numeric_limits< unsigned >::max() );

    EVMSchedule const shanghai = ShanghaiForkPatch::makeSchedule( before );
    BOOST_REQUIRE( shanghai.havePush0 );
    BOOST_REQUIRE( shanghai.warmCoinbase );
    BOOST_REQUIRE_EQUAL( shanghai.initcodeWordGas, 2u );
    BOOST_REQUIRE_EQUAL( shanghai.maxCodeSize, 64u * 1024 );
    BOOST_REQUIRE_EQUAL( shanghai.maxInitcodeSize, c_skaleMaxInitcodeSize );

    // A schedule without a code size limit keeps initcode unlimited instead of wrapping around
    BOOST_REQUIRE_EQUAL( ShanghaiForkPatch::makeSchedule( FrontierSchedule ).maxInitcodeSize,
        std::numeric_limits< unsigned >::max() );
}

BOOST_AUTO_TEST_CASE( scheduleFollowsCommittedBlockTimestamp ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    cp.setPatchTimestamp( SchainPatchEnum::ShanghaiForkPatch, 100 );
    SchainPatch::init( cp );

    EVMSchedule const before = cp.makeEvmSchedule( 99, 1 );
    BOOST_REQUIRE( !before.warmCoinbase );
    BOOST_REQUIRE_EQUAL( before.initcodeWordGas, 0u );

    EVMSchedule const after = cp.makeEvmSchedule( 100, 1 );
    BOOST_REQUIRE( after.warmCoinbase );
    BOOST_REQUIRE( after.havePush0 );
    BOOST_REQUIRE_EQUAL( after.initcodeWordGas, 2u );
    BOOST_REQUIRE_EQUAL( after.maxInitcodeSize, c_skaleMaxInitcodeSize );
}

// EIP-3860 rule 2: a creation transaction's intrinsic gas includes 2 gas per initcode word.
BOOST_AUTO_TEST_CASE( creationIntrinsicGasChargesInitcodeWords ) {
    EVMSchedule const before = londonSchedule();
    EVMSchedule const shanghai = ShanghaiForkPatch::makeSchedule( before );
    for ( size_t const size : std::initializer_list< size_t >{
              0, 1, 31, 32, 33, 64, c_ethereumMaxInitcodeSize + 1, c_skaleMaxInitcodeSize } ) {
        bytes const data( size, 0x01 );
        int64_t const words = static_cast< int64_t >( ( size + 31 ) / 32 );
        BOOST_REQUIRE_EQUAL( TransactionBase::baseGasRequired( true, &data, shanghai ) -
                                 TransactionBase::baseGasRequired( true, &data, before ),
            2 * words );
        // A message call's data is not initcode
        BOOST_REQUIRE_EQUAL( TransactionBase::baseGasRequired( false, &data, shanghai ),
            TransactionBase::baseGasRequired( false, &data, before ) );
    }
}

// EIP-3860 rule 1: a creation transaction with initcode over the limit is invalid.
BOOST_AUTO_TEST_CASE( oversizedCreationTransactionIsInvalid ) {
    SchainPatchGuard guard;
    BlockHeader header;
    header.setNumber( 1 );
    header.setGasLimit( 100000000 );
    header.setTimestamp( 1 );
    header.setBaseFeePerGas( 0 );  // FAIR pre-enables London; the transactions pay gasPrice 0
    auto const verify = [&header]( ChainOperationParams const& _cp, size_t _initcodeSize ) {
        Transaction const tx( 0, 0, 10000000, bytes( _initcodeSize, 0 ), 0 );
        SealEngineFace::verifyTransaction(
            _cp, ImportRequirements::TransactionBasic, tx, 1, header, 0 );
    };

    PatchableChainParams shanghai( genesisInfo( Network::ConstantinopleTest ) );
    activateBerlin( shanghai, true );
    BOOST_REQUIRE_NO_THROW( verify( shanghai, c_ethereumMaxInitcodeSize + 1 ) );
    BOOST_REQUIRE_NO_THROW( verify( shanghai, c_skaleMaxInitcodeSize ) );
    BOOST_REQUIRE_THROW( verify( shanghai, c_skaleMaxInitcodeSize + 1 ), InitcodeSizeExceeded );

    PatchableChainParams berlin( genesisInfo( Network::ConstantinopleTest ) );
    activateBerlin( berlin, false );
    BOOST_REQUIRE_NO_THROW( verify( berlin, c_skaleMaxInitcodeSize + 1 ) );
}

// EIP-3651: COINBASE is in the access set from the start of the transaction.
BOOST_AUTO_TEST_CASE( coinbaseStartsWarm ) {
    SchainPatchGuard guard;
    BOOST_REQUIRE_EQUAL( coinbaseBalanceCost( false ), 2600 );
    BOOST_REQUIRE_EQUAL( coinbaseBalanceCost( true ), 100 );
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE( ShanghaiForkVMTests, ShanghaiVMFixture )

// EIP-3855: PUSH0 comes with Shanghai even when PushZeroPatch is off.
BOOST_AUTO_TEST_CASE( push0IsEnabled ) {
    bytes const code = fromHex( "5f60005260206000f3" );  // PUSH0 MSTORE(0, 0) RETURN(0, 32)
#ifndef FAIR
    // FAIR pre-enables PushZeroPatch, so PUSH0 is valid there without Shanghai
    BOOST_REQUIRE_THROW( run( false, code ), BadInstruction );
#endif
    BOOST_REQUIRE_EQUAL( run( true, code ), 0 );
}

// EIP-3860 rule 3, with SKALE's limit: initcode up to 131072 bytes deploys, including sizes
// over the EIP's 49152.
BOOST_AUTO_TEST_CASE( createAcceptsInitcodeUpToLimit ) {
    for ( Instruction const create : { Instruction::CREATE, Instruction::CREATE2 } ) {
        BOOST_REQUIRE( run( true, createCode( create, c_ethereumMaxInitcodeSize + 1 ) ) != 0 );
        BOOST_REQUIRE( run( true, createCode( create, c_skaleMaxInitcodeSize ) ) != 0 );
    }
}

BOOST_AUTO_TEST_CASE( createAbortsOnInitcodeOverLimit ) {
    for ( Instruction const create : { Instruction::CREATE, Instruction::CREATE2 } ) {
        BOOST_REQUIRE_THROW(
            run( true, createCode( create, c_skaleMaxInitcodeSize + 1 ) ), OutOfGas );
        // No limit before Shanghai
        BOOST_REQUIRE( run( false, createCode( create, c_skaleMaxInitcodeSize + 1 ) ) != 0 );
    }
}

// The size check must come before the balance check, which would only push 0 (see
// execution-specs issue #914).
BOOST_AUTO_TEST_CASE( initcodeLimitPrecedesBalanceCheck ) {
    // PUSH1 0 (salt), PUSH3 131073 (size), PUSH1 0 (offset), PUSH1 1 (value), CREATE2, by a
    // contract with zero balance; then MSTORE(0, result) RETURN(0, 32)
    bytes const code = fromHex( "60006202000160006001f560005260206000f3" );
    BOOST_REQUIRE_THROW( run( true, code ), OutOfGas );
    BOOST_REQUIRE_EQUAL( run( false, code ), 0 );  // insufficient balance, CREATE2 returns 0
}

// EIP-3860 rule 4: CREATE and CREATE2 pay 2 gas per initcode word.
BOOST_AUTO_TEST_CASE( createChargesInitcodeWordGas ) {
    for ( Instruction const create : { Instruction::CREATE, Instruction::CREATE2 } ) {
        BOOST_REQUIRE_EQUAL( createCost( true, create, 0 ), createCost( false, create, 0 ) );
        BOOST_REQUIRE_EQUAL( createCost( true, create, 65 ) - createCost( false, create, 65 ),
            2 * 3 );  // 65 bytes = 3 words
    }
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE( ShanghaiForkHeaderTests, TestOutputHelperFixture )

// EIP-4895: the header gains withdrawalsRoot after baseFeePerGas, Ethereum's 17-field layout.
BOOST_AUTO_TEST_CASE( headerCarriesEmptyWithdrawalsRoot ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    activatePatches( cp, { SchainPatchEnum::LondonForkPatch, SchainPatchEnum::ShanghaiForkPatch } );
    BlockHeader const header = makeHeader( 100 );
    BOOST_REQUIRE( header.hasWithdrawalsRoot() );
    BOOST_REQUIRE_EQUAL( header.withdrawalsRoot(), EmptyTrie );

    bytes const encoded = encode( header );
    RLP const rlp( encoded );
    BOOST_REQUIRE_EQUAL( rlp.itemCount(), 17u );
    BOOST_REQUIRE_EQUAL( rlp[15].toInt< u256 >(), 7 );
    BOOST_REQUIRE_EQUAL( rlp[16].toHash< h256 >( RLP::VeryStrict ), EmptyTrie );
    BOOST_REQUIRE_EQUAL( header.hash(), sha3( encoded ) );

    // The seal-less encoding keeps withdrawalsRoot last
    bytes const unsealedEncoded = encode( header, WithoutSeal );
    RLP const unsealed( unsealedEncoded );
    BOOST_REQUIRE_EQUAL( unsealed.itemCount(), 15u );
    BOOST_REQUIRE_EQUAL( unsealed[14].toHash< h256 >( RLP::VeryStrict ), EmptyTrie );

    BlockHeader const decoded( encoded, HeaderData );
    BOOST_REQUIRE( decoded == header );
    BOOST_REQUIRE_EQUAL( decoded.hash(), header.hash() );
    BOOST_REQUIRE_EQUAL( decoded.prevRandao(), h256( 0xbeef ) );
    BOOST_REQUIRE_EQUAL( decoded.baseFeePerGas(), 7 );
    BOOST_REQUIRE( encode( decoded ) == encoded );
}

BOOST_AUTO_TEST_CASE( headerLayoutFollowsActivation ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    cp.setPatchTimestamp( SchainPatchEnum::LondonForkPatch, 1 );
    cp.setPatchTimestamp( SchainPatchEnum::ShanghaiForkPatch, 100 );
    SchainPatch::init( cp );

    // London only, before Shanghai activates: 16 fields
    BlockHeader const london = makeHeader( 99 );
    BOOST_REQUIRE( !london.hasWithdrawalsRoot() );
    BOOST_REQUIRE_EQUAL( fieldCount( london ), 16u );

    // From the activation timestamp on: 17 fields
    BOOST_REQUIRE( makeHeader( 100 ).hasWithdrawalsRoot() );
    BOOST_REQUIRE_EQUAL( fieldCount( makeHeader( 100 ) ), 17u );

    // Without the Paris seal the layout does not change at the activation timestamp: 14 fields
    BOOST_REQUIRE_EQUAL( fieldCount( makeHeader( 99, false ) ), 14u );
    BOOST_REQUIRE( !makeHeader( 100, false ).hasWithdrawalsRoot() );
    BOOST_REQUIRE_EQUAL( fieldCount( makeHeader( 100, false ) ), 14u );

    // Genesis never carries baseFeePerGas or withdrawalsRoot
    BlockHeader genesis = makeHeader( 100 );
    genesis.setNumber( 0 );
    BOOST_REQUIRE( !genesis.hasWithdrawalsRoot() );
    BOOST_REQUIRE_EQUAL( fieldCount( genesis ), unsigned{ BlockHeader::BasicFields } + 2u );
}

// Shanghai follows the block's own timestamp and the Paris seal follows the parent's, so a block
// can be past Shanghai with a pre-Paris parent: block 1 of a chain, or the block at a shared
// Paris/Shanghai activation. It keeps the London layout rather than getting a 15-field header that
// matches nothing in Ethereum.
BOOST_AUTO_TEST_CASE( headerWithoutParisSealKeepsLondonLayout ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    activatePatches( cp, { SchainPatchEnum::LondonForkPatch, SchainPatchEnum::ShanghaiForkPatch } );
    BlockHeader const header = makeHeader( 100, false );
    BOOST_REQUIRE( !header.hasWithdrawalsRoot() );

    bytes const encoded = encode( header );
    RLP const rlp( encoded );
    BOOST_REQUIRE_EQUAL( rlp.itemCount(), 14u );
    BOOST_REQUIRE_EQUAL( rlp[13].toInt< u256 >(), 7 );
    BOOST_REQUIRE_EQUAL( header.hash(), sha3( encoded ) );

    BlockHeader const decoded( encoded, HeaderData );
    BOOST_REQUIRE( decoded == header );
    BOOST_REQUIRE_EQUAL( decoded.hash(), header.hash() );
    BOOST_REQUIRE_EQUAL( decoded.baseFeePerGas(), 7 );
    BOOST_REQUIRE( !decoded.hasWithdrawalsRoot() );
    BOOST_REQUIRE( encode( decoded ) == encoded );

    BOOST_REQUIRE( !toJson( header ).isMember( "withdrawalsRoot" ) );
    BOOST_REQUIRE(
        !toJson( header, BlockDetails(), UncleHashes(), TransactionHashes(), nullptr, u256( 7 ) )
             .isMember( "withdrawals" ) );

    // baseFeePerGas and withdrawalsRoot without the seal (15 fields) is not a valid header
    RLPStream withoutSeal( rlp.itemCount() + 1 );
    for ( size_t i = 0; i < rlp.itemCount(); ++i )
        withoutSeal.appendRaw( rlp[i].data() );
    withoutSeal << EmptyTrie;
    BOOST_REQUIRE_THROW( BlockHeader( withoutSeal.out(), HeaderData ), InvalidBlockFormat );
}

// SKALE has no withdrawals, so any root other than the empty-list root is invalid.
BOOST_AUTO_TEST_CASE( nonEmptyWithdrawalsRootIsRejected ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    activatePatches( cp, { SchainPatchEnum::LondonForkPatch, SchainPatchEnum::ShanghaiForkPatch } );
    bytes const encoded = encode( makeHeader( 100 ) );
    RLP const rlp( encoded );

    RLPStream tampered( rlp.itemCount() );
    for ( size_t i = 0; i + 1 < rlp.itemCount(); ++i )
        tampered.appendRaw( rlp[i].data() );
    tampered << h256( 1 );
    BOOST_REQUIRE_THROW( BlockHeader( tampered.out(), HeaderData ), InvalidWithdrawalsRoot );
}

BOOST_AUTO_TEST_CASE( headerWithWrongFieldCountIsRejected ) {
    SchainPatchGuard guard;
    PatchableChainParams london( genesisInfo( Network::ConstantinopleTest ) );
    activatePatches( london, { SchainPatchEnum::LondonForkPatch } );
    bytes const londonShaped = encode( makeHeader( 100 ) );

    PatchableChainParams shanghai( genesisInfo( Network::ConstantinopleTest ) );
    activatePatches(
        shanghai, { SchainPatchEnum::LondonForkPatch, SchainPatchEnum::ShanghaiForkPatch } );
    bytes const shanghaiShaped = encode( makeHeader( 100 ) );
    BOOST_REQUIRE_THROW( BlockHeader( londonShaped, HeaderData ), InvalidBlockFormat );

    SchainPatch::init( london );
    BOOST_REQUIRE_THROW( BlockHeader( shanghaiShaped, HeaderData ), InvalidBlockFormat );
}

BOOST_AUTO_TEST_CASE( blockJsonHasEmptyWithdrawals ) {
    SchainPatchGuard guard;
    PatchableChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
    cp.setPatchTimestamp( SchainPatchEnum::LondonForkPatch, 1 );
    cp.setPatchTimestamp( SchainPatchEnum::ShanghaiForkPatch, 100 );
    SchainPatch::init( cp );

    BlockHeader const shanghai = makeHeader( 100 );
    BOOST_REQUIRE_EQUAL( toJson( shanghai )["withdrawalsRoot"].asString(), toJS( EmptyTrie ) );
    Json::Value const block =
        toJson( shanghai, BlockDetails(), UncleHashes(), TransactionHashes(), nullptr, u256( 7 ) );
    BOOST_REQUIRE( block["withdrawals"].isArray() );
    BOOST_REQUIRE_EQUAL( block["withdrawals"].size(), 0u );
    BOOST_REQUIRE_EQUAL( block["withdrawalsRoot"].asString(), toJS( EmptyTrie ) );

    BlockHeader const london = makeHeader( 99 );
    BOOST_REQUIRE( !toJson( london ).isMember( "withdrawalsRoot" ) );
    BOOST_REQUIRE(
        !toJson( london, BlockDetails(), UncleHashes(), TransactionHashes(), nullptr, u256( 7 ) )
             .isMember( "withdrawals" ) );
}

BOOST_AUTO_TEST_SUITE_END()
