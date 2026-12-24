/*
    Modifications Copyright (C) 2018 SKALE Labs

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
/** @file BlockHeader.cpp
 * @author Gav Wood <i@gavwood.com>
 * @date 2014
 */

#include "BlockHeader.h"
#include "Exceptions.h"
#include <libdevcore/Common.h>
#include <libdevcore/Log.h>
#include <libdevcore/OverlayDB.h>
#include <libdevcore/RLP.h>
#include <libdevcore/TrieDB.h>
#include <libdevcore/TrieHash.h>
#include <libethcore/Common.h>
#include <libethereum/SchainPatch.h>

using namespace std;
using namespace dev;
using namespace dev::eth;

bool BlockHeader::useTimestampHack = false;

BlockHeader::BlockHeader() {}

BlockHeader::BlockHeader( bytesConstRef _block, BlockDataType _bdt, h256 const& _hashWith ) {
    RLP header = _bdt == BlockData ? extractHeader( _block ) : RLP( _block );
    m_hash = _hashWith ? _hashWith : sha3( header.data() );
    populate( header );
}

BlockHeader::BlockHeader( BlockHeader const& _other )
    : m_parentHash( _other.parentHash() ),
      m_sha3Uncles( _other.sha3Uncles() ),
      m_stateRoot( _other.stateRoot() ),
      m_transactionsRoot( _other.transactionsRoot() ),
      m_receiptsRoot( _other.receiptsRoot() ),
      m_logBloom( _other.logBloom() ),
      m_number( _other.number() ),
      m_gasLimit( _other.gasLimit() ),
      m_gasUsed( _other.gasUsed() ),
      m_extraData( _other.extraData() ),
      m_timestamp( _other.timestamp() ),
      m_author( _other.author() ),
      m_difficulty( _other.difficulty() ),
      m_baseFeePerGas( _other.baseFeePerGas() ),
      m_seal( _other.seal() ),
      m_hash( _other.hashRawRead() ),
      m_hashWithout( _other.hashWithoutRawRead() ) {
    assert( *this == _other );
}

BlockHeader& BlockHeader::operator=( BlockHeader const& _other ) {
    if ( this == &_other )
        return *this;
    m_parentHash = _other.parentHash();
    m_sha3Uncles = _other.sha3Uncles();
    m_stateRoot = _other.stateRoot();
    m_transactionsRoot = _other.transactionsRoot();
    m_receiptsRoot = _other.receiptsRoot();
    m_logBloom = _other.logBloom();
    m_number = _other.number();
    m_gasLimit = _other.gasLimit();
    m_gasUsed = _other.gasUsed();
    m_extraData = _other.extraData();
    m_timestamp = _other.timestamp();
    m_author = _other.author();
    m_difficulty = _other.difficulty();
    m_baseFeePerGas = _other.baseFeePerGas();
    std::vector< bytes > seal = _other.seal();
    {
        Guard l( m_sealLock );
        m_seal = std::move( seal );
    }
    h256 hash = _other.hashRawRead();
    h256 hashWithout = _other.hashWithoutRawRead();
    {
        Guard l( m_hashLock );
        m_hash = std::move( hash );
        m_hashWithout = std::move( hashWithout );
    }
    assert( *this == _other );
    return *this;
}

void BlockHeader::clear() {
    m_parentHash = h256();
    m_sha3Uncles = EmptyListSHA3;
    m_author = Address();
    m_stateRoot = EmptyTrie;
    m_transactionsRoot = EmptyTrie;
    m_receiptsRoot = EmptyTrie;
    m_logBloom = LogBloom();
    m_difficulty = 0;
    m_baseFeePerGas = 1;
    m_number = 0;
    m_gasLimit = 0;
    m_gasUsed = 0;
    m_timestamp = -1;
    m_extraData.clear();
    m_seal.clear();
    noteDirty();
}

h256 BlockHeader::hash( IncludeSeal _i ) const {
    h256 dummy;
    Guard l( m_hashLock );
    h256& memo = _i == WithSeal ? m_hash : _i == WithoutSeal ? m_hashWithout : dummy;
    if ( !memo ) {
        RLPStream s;
        streamRLP( s, _i );
        memo = sha3( s.out() );
    }
    return memo;
}

void BlockHeader::streamRLPFields( RLPStream& _s ) const {
    _s << m_parentHash << m_sha3Uncles << m_author << m_stateRoot << m_transactionsRoot
       << m_receiptsRoot << m_logBloom << m_difficulty << m_number << m_gasLimit << m_gasUsed
       << ( useTimestampHack ? ( m_number + 1 ) : m_timestamp ) << m_extraData;
}

// The seal of a block whose parent is post-Paris: prevRandao and nonce (see Ethash::verify).
static const unsigned c_parisSealFields = 2;

// EIP-4895: only a header with the Paris seal ends with withdrawalsRoot, which gives Ethereum's
// 17-field Shanghai layout. A block past Shanghai with a pre-Paris parent keeps the London layout.
static bool headerHasWithdrawalsRoot( time_t _timestamp, int64_t _number, size_t _sealFields ) {
    return _number > 0 && _sealFields == c_parisSealFields &&
           LondonForkPatch::isEnabledWhen( _timestamp ) &&
           ShanghaiForkPatch::isEnabledWhen( _timestamp );
}

bool BlockHeader::hasWithdrawalsRoot() const {
    return headerHasWithdrawalsRoot(
        static_cast< time_t >( timestamp() ), number(), sealFieldCount() );
}

// EIP-4844 and EIP-4788: Cancun appends blobGasUsed, excessBlobGas and parentBeaconBlockRoot to
// the Shanghai layout, which gives Ethereum's 20-field Cancun header.
static const unsigned c_cancunFields = 3;

static bool headerHasCancunFields( time_t _timestamp, int64_t _number, size_t _sealFields ) {
    return headerHasWithdrawalsRoot( _timestamp, _number, _sealFields ) &&
           CancunForkPatch::isEnabledWhen( _timestamp );
}

bool BlockHeader::hasCancunFields() const {
    return headerHasCancunFields(
        static_cast< time_t >( timestamp() ), number(), sealFieldCount() );
}

void BlockHeader::streamRLP( RLPStream& _s, IncludeSeal _i ) const {
    // Genesis (block 0) never carries baseFeePerGas in its RLP, even if its timestamp falls
    // inside the London-active range. This keeps the genesis hash stable across London
    // activation and matches the parser-side expectation in populate() below.
    const bool london = LondonForkPatch::isEnabledWhen( static_cast< time_t >( timestamp() ) );
    const bool writeBaseFee = london && number() > 0;
    // No m_sealLock: hash() holds m_hashLock here, and setSeal() takes them in the opposite order.
    const bool writeWithdrawalsRoot =
        headerHasWithdrawalsRoot( static_cast< time_t >( timestamp() ), number(), m_seal.size() );
    const bool writeCancunFields =
        headerHasCancunFields( static_cast< time_t >( timestamp() ), number(), m_seal.size() );
    if ( _i != OnlySeal ) {
        _s.appendList( BlockHeader::BasicFields + ( writeBaseFee ? 1 : 0 ) +
                       ( writeWithdrawalsRoot ? 1 : 0 ) +
                       ( writeCancunFields ? c_cancunFields : 0 ) +
                       ( _i == WithoutSeal ? 0 : m_seal.size() ) );
        BlockHeader::streamRLPFields( _s );
    }
    if ( _i != WithoutSeal )
        for ( unsigned i = 0; i < m_seal.size(); ++i )
            _s.appendRaw( m_seal[i] );
    if ( _i != OnlySeal ) {
        if ( writeBaseFee )
            _s << m_baseFeePerGas;
        if ( writeWithdrawalsRoot )
            _s << EmptyTrie;  // SKALE has no withdrawals: always the empty-list root
        if ( writeCancunFields )
            _s << blobGasUsed() << excessBlobGas() << parentBeaconBlockRoot();
    }
}

h256 BlockHeader::headerHashFromBlock( bytesConstRef _block ) {
    return sha3( RLP( _block )[0].data() );
}

RLP BlockHeader::extractHeader( bytesConstRef _block ) {
    RLP root( _block );
    if ( !root.isList() )
        BOOST_THROW_EXCEPTION( InvalidBlockFormat() << errinfo_comment( "Block must be a list" )
                                                    << BadFieldError( 0, _block.toString() ) );
    RLP header = root[0];
    if ( !header.isList() )
        BOOST_THROW_EXCEPTION( InvalidBlockFormat()
                               << errinfo_comment( "Block header must be a list" )
                               << BadFieldError( 0, header.data().toString() ) );
    if ( !root[1].isList() )
        BOOST_THROW_EXCEPTION( InvalidBlockFormat()
                               << errinfo_comment( "Block transactions must be a list" )
                               << BadFieldError( 1, root[1].data().toString() ) );
    if ( !root[2].isList() )
        BOOST_THROW_EXCEPTION( InvalidBlockFormat()
                               << errinfo_comment( "Block uncles must be a list" )
                               << BadFieldError( 2, root[2].data().toString() ) );
    return header;
}

void BlockHeader::populate( RLP const& _header ) {
    int field = 0;
    try {
        m_parentHash = _header[field = 0].toHash< h256 >( RLP::VeryStrict );
        m_sha3Uncles = _header[field = 1].toHash< h256 >( RLP::VeryStrict );
        m_author = _header[field = 2].toHash< Address >( RLP::VeryStrict );
        m_stateRoot = _header[field = 3].toHash< h256 >( RLP::VeryStrict );
        m_transactionsRoot = _header[field = 4].toHash< h256 >( RLP::VeryStrict );
        m_receiptsRoot = _header[field = 5].toHash< h256 >( RLP::VeryStrict );
        m_logBloom = _header[field = 6].toHash< LogBloom >( RLP::VeryStrict );
        m_difficulty = _header[field = 7].toInt< u256 >();
        m_number = _header[field = 8].toPositiveInt64();
        m_gasLimit = _header[field = 9].toInt< u256 >();
        m_gasUsed = _header[field = 10].toInt< u256 >();
        m_timestamp = _header[field = 11].toPositiveInt64();
        m_extraData = _header[field = 12].toBytes();
        m_seal.clear();
        m_baseFeePerGas = 0;
        const time_t ownTimestamp = static_cast< time_t >( m_timestamp );
        const bool london = LondonForkPatch::isEnabledWhen( ownTimestamp );
        // Genesis (block 0) never carries baseFeePerGas in its RLP regardless of London status.
        // All subsequent London blocks written by streamRLP() always include it after the seal.
        const bool expectBaseFee = london && m_number > 0;
        const unsigned totalItems = _header.itemCount();
        // Non-genesis London headers have 14 items (no seal), 16 (2-field seal), 17 (seal and
        // withdrawalsRoot) or 20 (and the Cancun fields). Reject other counts to avoid misreading
        // a seal field.
        bool expectWithdrawalsRoot = false;
        bool expectCancunFields = false;
        if ( expectBaseFee ) {
            const bool sealedHasWithdrawalsRoot =
                headerHasWithdrawalsRoot( ownTimestamp, m_number, c_parisSealFields );
            const bool sealedHasCancunFields =
                headerHasCancunFields( ownTimestamp, m_number, c_parisSealFields );
            const unsigned emptySealShape = BasicFields + 0 + 1;
            const unsigned twoFieldSealShape = BasicFields + c_parisSealFields + 1 +
                                               ( sealedHasWithdrawalsRoot ? 1 : 0 ) +
                                               ( sealedHasCancunFields ? c_cancunFields : 0 );
            if ( totalItems != emptySealShape && totalItems != twoFieldSealShape ) {
                BOOST_THROW_EXCEPTION(
                    InvalidBlockFormat()
                    << errinfo_comment( "London block header has wrong field count (expected 14 "
                                        "for an empty seal, or 16 for a 2-field seal, 17 once "
                                        "Shanghai adds withdrawalsRoot and 20 once Cancun adds "
                                        "its fields; a field may be missing or the seal length "
                                        "is wrong)" )
                    << BadFieldError( 13, std::string( "<missing-or-misaligned>" ) ) );
            }
            expectWithdrawalsRoot = sealedHasWithdrawalsRoot && totalItems == twoFieldSealShape;
            expectCancunFields = sealedHasCancunFields && totalItems == twoFieldSealShape;
        }
        const unsigned trailingFields = ( expectBaseFee ? 1 : 0 ) +
                                        ( expectWithdrawalsRoot ? 1 : 0 ) +
                                        ( expectCancunFields ? c_cancunFields : 0 );
        const unsigned sealEnd = totalItems - trailingFields;
        for ( unsigned i = 13; i < sealEnd; ++i )
            m_seal.push_back( _header[i].data().toBytes() );
        if ( expectBaseFee ) {
            m_baseFeePerGas = _header[field = sealEnd].toInt< u256 >();
        }
        // The root is not stored: streamRLP() always writes EmptyTrie, so accepting any other
        // value here would change the header's hash when it is re-encoded.
        if ( expectWithdrawalsRoot &&
             _header[field = sealEnd + 1].toHash< h256 >( RLP::VeryStrict ) != EmptyTrie )
            BOOST_THROW_EXCEPTION( InvalidBlockFormat() << errinfo_comment(
                                       "withdrawalsRoot is not the empty-list root" ) );
        if ( expectCancunFields &&
             ( _header[field = sealEnd + 2].toInt< u256 >() != blobGasUsed() ||
                 _header[field = sealEnd + 3].toInt< u256 >() != excessBlobGas() ||
                 _header[field = sealEnd + 4].toHash< h256 >( RLP::VeryStrict ) !=
                     parentBeaconBlockRoot() ) )
            BOOST_THROW_EXCEPTION( InvalidBlockFormat() << errinfo_comment(
                                       "blob gas or parentBeaconBlockRoot is not zero" ) );
    } catch ( Exception const& _e ) {
        _e << errinfo_name( "invalid block header format" )
           << BadFieldError( field, toHex( _header[field].data().toBytes() ) );
        throw;
    }
}

void BlockHeader::populateFromParent( BlockHeader const& _parent ) {
    m_stateRoot = _parent.stateRoot();
    m_number = _parent.m_number + 1;
    m_parentHash = _parent.m_hash;
    m_gasLimit = _parent.m_gasLimit;
    m_difficulty = _parent.m_difficulty;
    // EIP-3675 (Paris): post-merge blocks must carry difficulty 0. Activation is
    // keyed to the parent timestamp, same as the check in SealEngineFace::verify.
    if ( ParisForkPatch::isEnabledWhen( static_cast< time_t >( _parent.timestamp() ) ) )
        m_difficulty = 0;
    m_gasUsed = 0;
    m_baseFeePerGas = _parent.m_baseFeePerGas;
    // At London activation, the parent may be a pre-London block with baseFeePerGas=0
    // (no field 13 in its RLP). Ensure the first post-London block starts at 1.
    if ( LondonForkPatch::isEnabledWhen( static_cast< time_t >( m_timestamp ) ) &&
         m_baseFeePerGas == 0 )
        m_baseFeePerGas = 1;
}

void BlockHeader::verify( Strictness _s, BlockHeader const& _parent, bytesConstRef _block ) const {
    if ( m_number > ~( unsigned ) 0 )
        BOOST_THROW_EXCEPTION( InvalidNumber() );

    if ( _s != CheckNothingNew && m_gasUsed > m_gasLimit )
        BOOST_THROW_EXCEPTION(
            TooMuchGasUsed() << RequirementError( bigint( m_gasLimit ), bigint( m_gasUsed ) ) );

    if ( _parent ) {
        if ( m_parentHash && _parent.hash() != m_parentHash )
            BOOST_THROW_EXCEPTION( InvalidParentHash() );

        if ( m_timestamp < _parent.m_timestamp )
            BOOST_THROW_EXCEPTION( InvalidTimestamp() );

        if ( m_number != _parent.m_number + 1 )
            BOOST_THROW_EXCEPTION( InvalidNumber() );
    }

    if ( _block ) {
        RLP root( _block );

        auto txList = root[1];
        auto expectedRoot = trieRootOver(
            txList.itemCount(), [&]( unsigned i ) { return rlp( i ); },
            [&]( unsigned i ) { return txList[i].data().toBytes(); } );

        BOOST_LOG( m_loggerDebug ) << "Expected trie root: " << toString( expectedRoot );
        if ( m_transactionsRoot != expectedRoot ) {
            OverlayDB tm;
            GenericTrieDB< OverlayDB > transactionsTrie( &tm );
            transactionsTrie.init();

            vector< bytesConstRef > txs;

            for ( unsigned i = 0; i < txList.itemCount(); ++i ) {
                RLPStream k;
                k << i;

                transactionsTrie.insert( &k.out(), txList[i].data() );

                txs.push_back( txList[i].data() );
                BOOST_LOG( m_loggerDebug ) << toHex( k.out() ) << toHex( txList[i].data() );
            }
            BOOST_LOG( m_loggerDebug ) << "trieRootOver" << expectedRoot;
            BOOST_LOG( m_loggerDebug ) << "orderedTrieRoot" << orderedTrieRoot( txs );
            BOOST_LOG( m_loggerDebug ) << "TrieDB" << transactionsTrie.root();
            BOOST_LOG( m_loggerDebug ) << "Contents:";
            for ( auto const& t : txs )
                BOOST_LOG( m_loggerDebug ) << toHex( t );

            BOOST_THROW_EXCEPTION( InvalidTransactionsRoot()
                                   << Hash256RequirementError( expectedRoot, m_transactionsRoot ) );
        }
        BOOST_LOG( m_loggerDebug ) << "Expected uncle hash: " << toString( sha3( root[2].data() ) );
        if ( m_sha3Uncles != sha3( root[2].data() ) )
            BOOST_THROW_EXCEPTION( InvalidUnclesHash() << Hash256RequirementError(
                                       sha3( root[2].data() ), m_sha3Uncles ) );
    }
}

void BlockHeader::setTimestamp( int64_t _v ) {
    m_timestamp = _v;
    if ( useTimestampHack )
        m_timestamp = this->number() + 1;
    noteDirty();
}

void BlockHeader::setNumber( int64_t _v ) {
    m_number = _v;
    if ( useTimestampHack )
        m_timestamp = _v + 1;
    noteDirty();
}

int64_t BlockHeader::timestamp() const {
    if ( useTimestampHack )
        return m_number + 1;
    else
        return m_timestamp;
}
