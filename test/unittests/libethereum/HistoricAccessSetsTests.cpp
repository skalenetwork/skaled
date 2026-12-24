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
/** @file HistoricAccessSetsTests.cpp
 * @date 2026
 * EIP-2929/EIP-2930 access sets in historic execution. AlethExecutive, which serves debug_trace*
 * and eth_call/eth_estimateGas at past blocks, must charge the same warm and cold access gas as
 * the live Executive that executed the block.
 */

#ifdef HISTORIC_STATE

#include <libdevcore/RLP.h>
#include <libethashseal/GenesisInfo.h>
#include <libethcore/BlockHeader.h>
#include <libethereum/ChainParams.h>
#include <libethereum/LastBlockHashesFace.h>
#include <libethereum/SchainPatch.h>
#include <libethereum/Transaction.h>
#include <libevm/Instruction.h>
#include <libhistoric/HistoricState.h>
#include <libskale/State.h>
#include <test/tools/libtesteth/TestOutputHelper.h>
#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace dev;
using namespace dev::eth;
using namespace dev::test;
using skale::Permanence;

namespace {

// EIP-2929 gas for an account or storage slot that is already in the access sets, and for the
// first access to an account or to a storage slot.
constexpr int c_warm = 100;
constexpr int c_coldAccount = 2600;
constexpr int c_coldSlot = 2100;

constexpr unsigned c_gasLimit = 1000000;

Address const c_identityPrecompile{ 0x04 };
// Enabled by MlDsaPrecompilePatch.
Address const c_mlDsa44Precompile{ 0x1012 };

// Restores the default SchainPatch parameters (every patch disabled) when a test ends.
struct PatchResetGuard {
    ~PatchResetGuard() {
        ChainParams cp( genesisInfo( Network::ConstantinopleTest ) );
        SchainPatch::init( cp );
        SchainPatch::useLatestBlockTimestamp( 0 );
    }
};

// Chain parameters that can bind one more precompiled. Only the config loader binds them otherwise.
class TestChainParams : public ChainParams {
public:
    using ChainParams::ChainParams;

    void bindPrecompiled( Address const& _address ) {
        precompiled[_address] = precompiled.at( c_identityPrecompile );
        rebuildPrecompiledAddresses();
    }
};

class FixedLastBlockHashes : public LastBlockHashesFace {
public:
    h256s precedingHashes( h256 const& ) const override { return h256s( 256, h256() ); }
    void clear() override {}
};

// Assembles the bytecode of the test contracts.
class Assembler {
public:
    Assembler& op( Instruction _instruction ) {
        m_code.push_back( static_cast< uint8_t >( _instruction ) );
        return *this;
    }
    Assembler& push1( uint8_t _value ) { return op( Instruction::PUSH1 ).raw( bytes{ _value } ); }
    Assembler& push20( Address const& _address ) {
        return op( Instruction::PUSH20 ).raw( _address.asBytes() );
    }
    // BALANCE of the address on top of the stack; the result is discarded.
    Assembler& balance() { return op( Instruction::BALANCE ).op( Instruction::POP ); }
    Assembler& balance( Address const& _address ) { return push20( _address ).balance(); }
    // SLOAD of _slot; the result is discarded.
    Assembler& sload( uint8_t _slot ) {
        return push1( _slot ).op( Instruction::SLOAD ).op( Instruction::POP );
    }
    // _call to _address with all available gas and no value, input or output; the result is
    // discarded.
    Assembler& call( Instruction _call, Address const& _address ) {
        push1( 0 ).push1( 0 ).push1( 0 ).push1( 0 );  // out size, out offset, in size, in offset
        if ( _call == Instruction::CALL )
            push1( 0 );  // value
        return push20( _address ).op( Instruction::GAS ).op( _call ).op( Instruction::POP );
    }
    // CREATE that runs _initcode (at most 32 bytes); leaves the new address on the stack.
    Assembler& create( bytes const& _initcode ) {
        bytes word( 32, 0 );
        std::copy( _initcode.begin(), _initcode.end(), word.begin() );
        op( Instruction::PUSH32 ).raw( word ).push1( 0 ).op( Instruction::MSTORE );
        return push1( static_cast< uint8_t >( _initcode.size() ) )
            .push1( 0 )  // offset
            .push1( 0 )  // value
            .op( Instruction::CREATE );
    }
    Assembler& revert() { return push1( 0 ).push1( 0 ).op( Instruction::REVERT ); }
    bytes const& code() const { return m_code; }

private:
    Assembler& raw( bytes const& _bytes ) {
        m_code.insert( m_code.end(), _bytes.begin(), _bytes.end() );
        return *this;
    }

    bytes m_code;
};

// RLP of one access list entry: [address, [storage keys]].
bytes accessListEntry( Address const& _address, std::vector< u256 > const& _keys ) {
    RLPStream keys;
    keys.appendList( _keys.size() );
    for ( u256 const& key : _keys )
        keys << h256( key );
    RLPStream entry;
    entry.appendList( 2 );
    entry << _address;
    entry.appendRaw( keys.out() );
    return entry.out();
}

// A type 1 (EIP-2930) transaction. Only the RLP decoder sets an access list otherwise.
class AccessListTransaction : public Transaction {
public:
    AccessListTransaction( Transaction const& _base, std::vector< bytes > _accessList )
        : Transaction( _base ) {
        forceType( TransactionType::Type1 );
        m_accessList = std::move( _accessList );
    }
};

// Describes the first step at which two traces differ; empty if they are the same.
std::string firstDivergence(
    std::vector< std::string > const& _live, std::vector< std::string > const& _historic ) {
    size_t step = 0;
    while ( step < _live.size() && step < _historic.size() && _live[step] == _historic[step] )
        ++step;
    if ( step == _live.size() && step == _historic.size() )
        return {};
    auto const at = []( std::vector< std::string > const& _trace, size_t _step ) {
        return _step < _trace.size() ? _trace[_step] : std::string( "<end of trace>" );
    };
    return "step " + std::to_string( step ) + ": live '" + at( _live, step ) + "', historic '" +
           at( _historic, step ) + "'";
}

class HistoricAccessSetsFixture : public TestOutputHelperFixture {
public:
    // What an executive did with a transaction.
    struct Execution {
        u256 gasUsed;
        TransactionException excepted = TransactionException::None;
        // One entry per VM step: call depth, instruction, its gas cost and the gas left.
        std::vector< std::string > steps;
        // Gas charged by each BALANCE and SLOAD, in execution order.
        std::vector< int > accessCosts;
    };

    HistoricAccessSetsFixture() { activate( SchainPatchEnum::BerlinForkPatch ); }

    // Activates _patch from timestamp 1, the timestamp of the executed block.
    void activate( SchainPatchEnum _patch ) {
        m_chainParams.setPatchTimestamps( { { _patch, 1 } } );
        SchainPatch::init( m_chainParams );
        SchainPatch::useLatestBlockTimestamp( 1 );
    }

    void setCode( Address const& _address, bytes const& _code ) { m_code[_address] = _code; }

    void bindPrecompiled( Address const& _address ) { m_chainParams.bindPrecompiled( _address ); }

    Transaction callTransaction( Address const& _to ) const {
        return sign( Transaction( 0, 0, c_gasLimit, _to, bytes(), 0 ) );
    }

    Transaction creationTransaction( bytes const& _initcode ) const {
        return sign( Transaction( 0, 0, c_gasLimit, _initcode, 0 ) );
    }

    Transaction accessListTransaction(
        Address const& _to, std::vector< bytes > const& _accessList ) const {
        return sign( AccessListTransaction(
            Transaction( 0, 0, c_gasLimit, _to, bytes(), 0 ), _accessList ) );
    }

    // Runs _tx through the live Executive and the historic AlethExecutive. The live run is the
    // reference: its BALANCE and SLOAD steps must cost _expectedAccessCosts, and the historic run
    // must match it step by step.
    void checkHistoricMatchesLive(
        Transaction const& _tx, std::vector< int > const& _expectedAccessCosts ) {
        Execution const live = executeLive( _tx );
        BOOST_REQUIRE( live.excepted == TransactionException::None );
        BOOST_CHECK_EQUAL_COLLECTIONS( live.accessCosts.begin(), live.accessCosts.end(),
            _expectedAccessCosts.begin(), _expectedAccessCosts.end() );

        Execution const historic = executeHistoric( _tx );
        BOOST_CHECK( historic.excepted == TransactionException::None );
        BOOST_CHECK_EQUAL( historic.gasUsed, live.gasUsed );
        BOOST_CHECK_EQUAL_COLLECTIONS( historic.accessCosts.begin(), historic.accessCosts.end(),
            live.accessCosts.begin(), live.accessCosts.end() );
        std::string const divergence = firstDivergence( live.steps, historic.steps );
        BOOST_CHECK_MESSAGE(
            divergence.empty(), "historic trace diverges from live trace at " << divergence );
    }

private:
    // Signs _tx as the sender, with this chain's id.
    Transaction sign( Transaction _tx ) const {
        _tx.forceChainId( m_chainParams.getChainId() );
#ifndef FAIR
        _tx.ignoreExternalGas();  // as eth_estimateGas does; there is no PoW to check
#endif
        _tx.sign( m_sender.secret() );
        BOOST_REQUIRE( _tx.hasSignature() );
        return _tx;
    }

    EnvInfo envInfo() const {
        BlockHeader header;
        header.setNumber( 1 );
        header.setGasLimit( 10000000 );
        header.setTimestamp( 1 );
        header.setBaseFeePerGas( 0 );  // FAIR pre-enables London; transactions pay gas price 0
        header.setAuthor( m_author );
        return EnvInfo{ header, m_lastBlockHashes, 1, 0, m_chainParams.getChainId() };
    }

    static OnOpFunc recorder( Execution& _execution ) {
        return [&_execution]( uint64_t, uint64_t, Instruction _instruction, bigint, bigint _gasCost,
                   bigint _gas, VMFace const*, ExtVMFace const* _ext ) {
            std::ostringstream step;
            step << "depth " << _ext->depth << " " << instructionInfo( _instruction ).name
                 << " cost " << _gasCost << " gas left " << _gas;
            _execution.steps.push_back( step.str() );
            if ( _instruction == Instruction::BALANCE || _instruction == Instruction::SLOAD )
                _execution.accessCosts.push_back( _gasCost.convert_to< int >() );
        };
    }

    // Executes _tx with the live Executive, as when the block was produced.
    Execution executeLive( Transaction const& _tx ) const {
        skale::State state = skale::State( 0 ).createStateCopyAndClearCaches();
        for ( auto const& [address, code] : m_code )
            state.setCode( address, bytes( code ), 0 );
        Execution execution;
        EnvInfo const env = envInfo();
        ExecutionResult const result =
            state.execute( env, m_chainParams, _tx, Permanence::Reverted, recorder( execution ) )
                .first;
        execution.gasUsed = result.gasUsed;
        execution.excepted = result.excepted;
        return execution;
    }

    // Executes _tx with the historic AlethExecutive, as debug_trace* and historic eth_call do.
    Execution executeHistoric( Transaction const& _tx ) const {
        HistoricState state( 0, -1, { dev::OverlayDB(), nullptr }, { dev::OverlayDB(), nullptr },
            skale::BaseState::Empty );
        for ( auto const& [address, code] : m_code )
            state.setCode( address, bytes( code ), 0 );
        Execution execution;
        EnvInfo const env = envInfo();
        ExecutionResult const result =
            state.execute( env, m_chainParams, _tx, Permanence::Reverted, recorder( execution ) )
                .first;
        execution.gasUsed = result.gasUsed;
        execution.excepted = result.excepted;
        return execution;
    }

    PatchResetGuard m_patchResetGuard;
    TestChainParams m_chainParams{ genesisInfo( Network::ConstantinopleTest ) };
    FixedLastBlockHashes m_lastBlockHashes;
    KeyPair m_sender{ KeyPair::create() };
    Address m_author{ KeyPair::create().address() };
    std::map< Address, bytes > m_code;
};

}  // namespace

BOOST_FIXTURE_TEST_SUITE( HistoricAccessSetsTests, HistoricAccessSetsFixture )

// Warm and cold accounts and storage slots across nested CALL, DELEGATECALL and CREATE frames,
// including frames that revert after warming something.
BOOST_AUTO_TEST_CASE( nestedFramesShareAccessSetsAndRevertTheirWarmings ) {
    Address const contract = KeyPair::create().address();
    Address const callee = KeyPair::create().address();
    Address const revertingCallee = KeyPair::create().address();
    Address const library = KeyPair::create().address();
    Address const revertingLibrary = KeyPair::create().address();
    Address const x = KeyPair::create().address();
    Address const y = KeyPair::create().address();
    Address const z = KeyPair::create().address();

    // X was warmed by the caller; Y is warmed here and stays warm after the call returns.
    setCode(
        callee, Assembler().balance( x ).balance( y ).op( Instruction::ORIGIN ).balance().code() );
    // Z is warmed here, then the revert makes it cold again.
    setCode( revertingCallee, Assembler().balance( z ).balance( x ).revert().code() );
    // Runs on the caller's storage: slot 1 is warm from the caller, slot 2 stays warm.
    setCode( library, Assembler().sload( 1 ).sload( 2 ).code() );
    // Slot 3 is warmed here, then the revert makes it cold again.
    setCode( revertingLibrary, Assembler().sload( 3 ).revert().code() );

    Assembler code;
    // Warm from the start of the transaction: the sender, the called contract and precompiles.
    code.op( Instruction::ORIGIN ).balance().op( Instruction::ADDRESS ).balance();
    code.balance( c_identityPrecompile ).call( Instruction::CALL, c_identityPrecompile );
    // The same slot twice within one frame.
    code.sload( 1 ).sload( 1 );
    // A callee sees the caller's warm addresses, and the caller sees the callee's.
    code.balance( x ).call( Instruction::CALL, callee ).balance( y ).balance( callee );
    code.call( Instruction::DELEGATECALL, library ).sload( 2 );
    // A callee that reverts discards what it warmed, but its own address stays warm.
    code.call( Instruction::CALL, revertingCallee ).balance( z ).balance( revertingCallee );
    code.call( Instruction::DELEGATECALL, revertingLibrary ).sload( 3 );
    // The initcode shares the access sets, and the new contract's address is warm afterwards.
    code.create( Assembler().op( Instruction::ORIGIN ).balance().code() ).balance();
    setCode( contract, code.code() );

    checkHistoricMatchesLive( callTransaction( contract ),
        {
            c_warm, c_warm, c_warm,         // sender, called contract, precompile
            c_coldSlot, c_warm,             // slot 1 twice
            c_coldAccount,                  // X
            c_warm, c_coldAccount, c_warm,  // in callee: X, Y, sender
            c_warm, c_warm,                 // Y, callee
            c_warm, c_coldSlot,             // in library: slot 1, slot 2
            c_warm,                         // slot 2
            c_coldAccount, c_warm,          // in revertingCallee: Z, X
            c_coldAccount, c_warm,          // Z, revertingCallee
            c_coldSlot,                     // in revertingLibrary: slot 3
            c_coldSlot,                     // slot 3
            c_warm,                         // in initcode: sender
            c_warm,                         // new contract
        } );
}

// EIP-2930: the addresses and storage keys in the transaction's access list start warm.
BOOST_AUTO_TEST_CASE( accessListEntriesStartWarm ) {
    Address const contract = KeyPair::create().address();
    Address const listed = KeyPair::create().address();
    Address const unlisted = KeyPair::create().address();
    setCode(
        contract, Assembler().balance( listed ).sload( 5 ).sload( 6 ).balance( unlisted ).code() );

    checkHistoricMatchesLive(
        accessListTransaction(
            contract, { accessListEntry( listed, {} ), accessListEntry( contract, { 5 } ) } ),
        { c_warm, c_warm, c_coldSlot, c_coldAccount } );
}

// A contract-creation transaction starts with the new contract's address warm.
BOOST_AUTO_TEST_CASE( creationTransactionStartsWithNewAddressWarm ) {
    bytes const initcode = Assembler()
                               .op( Instruction::ADDRESS )
                               .balance()
                               .op( Instruction::ORIGIN )
                               .balance()
                               .op( Instruction::COINBASE )
                               .balance()
                               .code();

    checkHistoricMatchesLive( creationTransaction( initcode ), { c_warm, c_warm, c_coldAccount } );
}

// EIP-3651: COINBASE starts warm from Shanghai on.
BOOST_AUTO_TEST_CASE( coinbaseStartsWarmFromShanghai ) {
    Address const contract = KeyPair::create().address();
    setCode( contract, Assembler().op( Instruction::COINBASE ).balance().code() );

    checkHistoricMatchesLive( callTransaction( contract ), { c_coldAccount } );

    activate( SchainPatchEnum::ShanghaiForkPatch );
    checkHistoricMatchesLive( callTransaction( contract ), { c_warm } );
}

// A precompiled that a patch enables starts warm only once that patch is active.
BOOST_AUTO_TEST_CASE( patchGatedPrecompiledStartsWarmOnceEnabled ) {
    bindPrecompiled( c_mlDsa44Precompile );
    Address const contract = KeyPair::create().address();
    setCode( contract, Assembler().balance( c_mlDsa44Precompile ).code() );

    checkHistoricMatchesLive( callTransaction( contract ), { c_coldAccount } );

    activate( SchainPatchEnum::MlDsaPrecompilePatch );
    checkHistoricMatchesLive( callTransaction( contract ), { c_warm } );
}

BOOST_AUTO_TEST_SUITE_END()

#endif  // HISTORIC_STATE
