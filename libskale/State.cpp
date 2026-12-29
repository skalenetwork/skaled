/*
    Copyright (C) 2018-present, SKALE Labs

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
/**
 * @file State.cpp
 * @author Dmytro Stebaiev
 * @date 2018
 */

#include "State.h"

#include <mutex>

#include <boost/filesystem.hpp>
#include <boost/utility/in_place_factory.hpp>

#include <libdevcore/DBImpl.h>
#include <libethcore/SealEngine.h>
#include <libethereum/CodeSizeCache.h>
#include <libethereum/Defaults.h>

#include "libweb3jsonrpc/Eth.h"
#include "libweb3jsonrpc/JsonHelper.h"

#include <skutils/console_colors.h>
#include <skutils/eth_utils.h>

#include <libethereum/BlockDetails.h>
#include <libethereum/SchainPatch.h>

namespace fs = boost::filesystem;

using namespace std;
using namespace dev;
using namespace skale;
using namespace skale::error;
using dev::eth::Account;
using dev::eth::EnvInfo;
using dev::eth::ExecutionResult;
using dev::eth::Executive;
using dev::eth::OnOpFunc;
using dev::eth::SealEngineFace;
using dev::eth::Transaction;
using dev::eth::TransactionReceipt;

#ifndef ETH_VMTRACE
#define ETH_VMTRACE 0
#endif

const std::map< std::pair< uint64_t, std::string >, uint64_t > State::txnsToSkipExecution{
    { { 1020352220, "3464b9a165a29fde2ce644882e82d99edbff5f530413f6cc18b26bf97e6478fb" }, 40729 },
    { { 1482601649, "d3f25440b752f4ad048b618554f71cec08a73af7bf88b6a7d55581f3a792d823" }, 32151 },
    { { 974399131, "fcd7ecb7c359af0a93a02e5d84957e0c6f90da4584c058e9c5e988b27a237693" }, 23700 },
    { { 1482601649, "6f2074cfe73a258c049ac2222101b7020461c2d40dcd5ab9587d5bbdd13e4c68" }, 55293 },
    { { 21, "95fb5557db8cc6de0aff3a64c18a6d9378b0d312b24f5d77e8dbf5cc0612d74f" }, 23232 }
};  // the last value is for the test

State::State( dev::u256 const& _accountStartNonce, boost::filesystem::path const& _dbPath,
    dev::h256 const& _genesis, BaseState _bs, dev::u256 _initialFunds
#ifndef FAIR
    ,
    dev::s256 _contractStorageLimit
#endif
#ifdef HISTORIC_STATE
    ,
    dev::s256 _maxHistoricStateDbSize
#endif
    )
    : x_db_ptr( make_shared< boost::shared_mutex >() ),
      m_accountStartNonce( _accountStartNonce ),
      m_initial_funds( _initialFunds )
#ifndef FAIR
      ,
      contractStorageLimit_( _contractStorageLimit )
#endif
#ifdef HISTORIC_STATE
      ,
      m_historicState( _accountStartNonce, _maxHistoricStateDbSize,
          dev::eth::HistoricState::openDB(
              boost::filesystem::path( std::string( _dbPath.string() )
                                           .append( "/" )
                                           .append( dev::eth::HISTORIC_STATE_DIR ) ),
              _genesis,
              _bs == BaseState::PreExisting ? dev::WithExisting::Trust : dev::WithExisting::Kill ),
          dev::eth::HistoricState::openDB(
              boost::filesystem::path( std::string( _dbPath.string() )
                                           .append( "/" )
                                           .append( dev::eth::HISTORIC_ROOTS_DIR ) ),
              _genesis,
              _bs == BaseState::PreExisting ? dev::WithExisting::Trust : dev::WithExisting::Kill ) )
#endif
{
    m_dataDir = _dbPath;
    if ( !m_dataDir.empty() ) {
        m_progressLog = std::make_shared< StateProgressLog >( m_dataDir );
    }
    m_db_ptr = make_shared< OverlayDB >( openDB( _dbPath, _genesis,
        _bs == BaseState::PreExisting ? dev::WithExisting::Trust : dev::WithExisting::Kill ) );

    auto state = createStateCopyAndClearCaches();
#ifndef FAIR
    totalStorageUsed_ = state.storageUsedTotal();
#endif
#ifdef HISTORIC_STATE
    m_historicState.setRootFromDB();
#endif

#ifndef FAIR
    m_fs_ptr = state.fs();
#endif
    if ( _bs == BaseState::PreExisting ) {
        BOOST_LOG( m_loggerDebug ) << "Using existing database";
    } else if ( _bs == BaseState::Empty ) {
        // Initialise to the state entailed by the genesis block; this guarantees the trie is built
        // correctly.
        m_db_ptr->clearDB();
    } else {
        throw std::logic_error( "Not implemented" );
    }
}

State::State( u256 const& _accountStartNonce, OverlayDB const& _db,
#ifdef HISTORIC_STATE
    std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > > const&
        _historicDb,
    std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > > const&
        _historicBlockToStateRootDb,
#endif
    skale::BaseState _bs, u256 _initialFunds
#ifndef FAIR
    ,
    s256 _contractStorageLimit
#endif
#ifdef HISTORIC_STATE
    ,
    s256 _maxHistoricStateDbSize
#endif
    )
    : x_db_ptr( make_shared< boost::shared_mutex >() ),
      m_db_ptr( make_shared< OverlayDB >( _db ) ),
      m_accountStartNonce( _accountStartNonce ),
      m_initial_funds( _initialFunds )
#ifndef FAIR
      ,
      contractStorageLimit_( _contractStorageLimit )
#endif
#ifdef HISTORIC_STATE
      ,
      m_historicState( _accountStartNonce, _maxHistoricStateDbSize, _historicDb,
          _historicBlockToStateRootDb, _bs )
#endif
{
    auto state = createStateCopyAndClearCaches();
#ifndef FAIR
    totalStorageUsed_ = state.storageUsedTotal();
#endif
#ifdef HISTORIC_STATE
    m_historicState.setRootFromDB();
#endif

#ifndef FAIR
    m_fs_ptr = state.fs();
#endif
    if ( _bs == BaseState::PreExisting ) {
        BOOST_LOG( m_loggerDebug ) << "Using existing database";
    } else if ( _bs == BaseState::Empty ) {
        // Initialise to the state entailed by the genesis block; this guarantees the trie is built
        // correctly.
        m_db_ptr->clearDB();
    } else {
        throw std::logic_error( "Not implemented" );
    }
}

#ifdef HISTORIC_STATE

// we do state import in 16 passes to minimize memory consumption
const uint64_t STATE_IMPORT_BATCH_COUNT = 16;

void State::populateHistoricStateFromSkaleState() {
    auto allAccountAddresses = this->addresses();

    BOOST_LOG( m_loggerInfo ) << "Number of addresses in statedb:" << allAccountAddresses.size();
    BOOST_LOG( m_loggerInfo ) << "Historic state does not yet exist. Populating historic state ...";
    BOOST_LOG( m_loggerInfo )
        << "Please be patient as it may take up to several hours for a large state";


    // this is done to save memory, otherwise OverlayDB will frow
    for ( uint64_t i = 0; i < STATE_IMPORT_BATCH_COUNT; i++ ) {
        populateHistoricStateBatchFromSkaleState( allAccountAddresses, i );
    }

    BOOST_LOG( m_loggerInfo ) << "Completed state import";
}


dev::eth::AccountMap State::getBatchOfAccounts(
    std::unordered_map< Address, u256 >& _allAccountAddresses, uint64_t _batchNumber ) {
    dev::eth::AccountMap accountBatch;

    for ( auto&& item : _allAccountAddresses ) {
        auto address = item.first;

        // we split addresses into 16 batches
        uint64_t first8BytesOfAddress = *( uint64_t* ) address.asArray().data();
        if ( first8BytesOfAddress % STATE_IMPORT_BATCH_COUNT != _batchNumber ) {
            continue;
        }

        Account account = *this->account( address );

        if ( addressHasCode( address ) ) {
            account.resetCode();
            account.setCode( bytes( code( address ) ), account.version() );
        }

        // mark the account changed so it will be written into the database
        account.changed();
        accountBatch.emplace( address, account );
    }

    return accountBatch;
}

void State::populateHistoricStateBatchFromSkaleState(
    std::unordered_map< Address, u256 >& _allAccountAddresses, uint64_t _batchNumber ) {
    BOOST_LOG( m_loggerInfo ) << "Now running batch " << _batchNumber << " out of "
                              << STATE_IMPORT_BATCH_COUNT;

    dev::eth::AccountMap accountMap = getBatchOfAccounts( _allAccountAddresses, _batchNumber );

    m_db_ptr->copyStorageIntoAccountMap( accountMap );

    m_historicState.commitExternalChanges( accountMap );
}
#endif

skale::OverlayDB State::openDB(
    fs::path const& _basePath, h256 const& _genesisHash, WithExisting _we ) {
    fs::path path = _basePath.empty() ? eth::Defaults::dbPath() : _basePath;

    if ( _we == WithExisting::Kill ) {
        BOOST_LOG( m_loggerDebug ) << "Killing state database (WithExisting::Kill).";
        fs::remove_all( path / fs::path( "state" ) );
    }

    path /= fs::path( toHex( _genesisHash.ref().cropped( 0, 4 ) ) ) /
            fs::path( toString( eth::c_databaseVersion ) );
    fs::create_directories( path );
    DEV_IGNORE_EXCEPTIONS( fs::permissions( path, fs::owner_all ) );

    fs::path state_path = path / fs::path( "state" );
    try {
        m_orig_db.reset( new db::DBImpl( state_path ) );
        std::unique_ptr< batched_io::batched_db > bdb = make_unique< batched_io::batched_db >();
        bdb->open( m_orig_db );
        assert( bdb->is_open() );
        BOOST_LOG( m_loggerDebug ) << "Opened state DB.";
        return OverlayDB( std::move( bdb ) );
    } catch ( boost::exception const& ex ) {
        BOOST_LOG( m_loggerWarning ) << boost::diagnostic_information( ex );
        if ( fs::space( path / fs::path( "state" ) ).available < 1024 ) {
            BOOST_LOG( m_loggerWarning )
                << "Not enough available space found on hard drive. Please free some up and "
                   "then "
                   "re-run. Bailing.";
            BOOST_THROW_EXCEPTION( eth::NotEnoughAvailableSpace() );
        } else {
            BOOST_LOG( m_loggerWarning )
                << "Database " << ( path / fs::path( "state" ) )
                << "already open. You appear to have another instance of ethereum running. "
                   "Bailing.";
            BOOST_THROW_EXCEPTION( eth::DatabaseAlreadyOpen() );
        }
    }
}

State::State( const State& _s )
#ifdef HISTORIC_STATE
    : m_historicState( _s.m_historicState )
#endif
{
    x_db_ptr = _s.x_db_ptr;
    m_db_ptr = _s.m_db_ptr;
    m_orig_db = _s.m_orig_db;
    m_cache = _s.m_cache;
    m_unchangedCacheEntries = _s.m_unchangedCacheEntries;
    m_nonExistingAccountsCache = _s.m_nonExistingAccountsCache;
    m_killedAccounts = _s.m_killedAccounts;
    m_deletedAccounts = _s.m_deletedAccounts;
    m_clearedStorage = _s.m_clearedStorage;
    m_accountStartNonce = _s.m_accountStartNonce;
    m_changeLog = _s.m_changeLog;
    m_initial_funds = _s.m_initial_funds;
    m_snap = _s.m_snap;
    m_isReadOnlySnapBasedState = _s.m_isReadOnlySnapBasedState;
    m_dataDir = _s.m_dataDir;
    m_progressLog = _s.m_progressLog;
#ifndef FAIR
    contractStorageLimit_ = _s.contractStorageLimit_;
    totalStorageUsed_ = _s.storageUsedTotal();
#endif
}

State& State::operator=( const State& _s ) {
    x_db_ptr = _s.x_db_ptr;
    m_db_ptr = _s.m_db_ptr;
    m_orig_db = _s.m_orig_db;
    m_cache = _s.m_cache;
    m_unchangedCacheEntries = _s.m_unchangedCacheEntries;
    m_nonExistingAccountsCache = _s.m_nonExistingAccountsCache;
    m_killedAccounts = _s.m_killedAccounts;
    m_deletedAccounts = _s.m_deletedAccounts;
    m_clearedStorage = _s.m_clearedStorage;
    m_accountStartNonce = _s.m_accountStartNonce;
    m_changeLog = _s.m_changeLog;
    m_initial_funds = _s.m_initial_funds;
    m_dataDir = _s.m_dataDir;
    m_progressLog = _s.m_progressLog;
#ifndef FAIR
    contractStorageLimit_ = _s.contractStorageLimit_;
    totalStorageUsed_ = _s.storageUsedTotal();
#endif
#ifdef HISTORIC_STATE
    m_historicState = _s.m_historicState;
#endif
#ifndef FAIR
    m_fs_ptr = _s.m_fs_ptr;
#endif
    m_snap = _s.m_snap;
    m_isReadOnlySnapBasedState = _s.m_isReadOnlySnapBasedState;

    return *this;
}

dev::h256 State::safeLastExecutedTransactionHash() {
    dev::h256 shaLastTx;
    if ( m_db_ptr )
        shaLastTx = m_db_ptr->getLastExecutedTransactionHash();
    return shaLastTx;
}

dev::eth::TransactionReceipts State::safePartialTransactionReceipts(
    eth::BlockNumber _blockNumber ) {
    dev::eth::TransactionReceipts partialTransactionReceipts;
    if ( m_db_ptr ) {
        auto rawTransactionReceipts = m_db_ptr->getPartialTransactionReceipts( _blockNumber );
        for ( auto&& rawTransactionReceipt : rawTransactionReceipts ) {
            dev::eth::TransactionReceipt receipt(
                bytesConstRef( rawTransactionReceipt.data(), rawTransactionReceipt.size() ) );
            partialTransactionReceipts.push_back( receipt );
        }
    }


    return partialTransactionReceipts;
}


void State::safeRemoveAllPartialTransactionReceipts() {
    if ( m_db_ptr ) {
        m_db_ptr->removeAllPartialTransactionReceipts();
    }
}

void State::safeRemoveLegacyPartialTransactionReceipts() {
    if ( m_db_ptr ) {
        m_db_ptr->cleanupLegacyTransactionReceipts();
    }
}


dev::eth::TransactionReceipts State::safeLegacyPartialTransactionReceipts() {
    if ( m_db_ptr ) {
        auto rawTransactionReceipts = m_db_ptr->getLegacyPartialTransactionReceipts();
        if ( !rawTransactionReceipts.empty() ) {
            dev::RLP rlp( rawTransactionReceipts );
            dev::eth::BlockReceipts blockReceipts( rlp );
            return blockReceipts.receipts;
        }
    }
    return dev::eth::TransactionReceipts();
}

void State::safeCommitLegacyPartialTransactionReceipts(
    const dev::eth::TransactionReceipts& _receipts ) {
    if ( m_db_ptr ) {
        dev::eth::BlockReceipts blockReceipts;
        blockReceipts.receipts.insert(
            blockReceipts.receipts.begin(), _receipts.begin(), _receipts.end() );
        m_db_ptr->setLegacyPartialTransactionReceipts( blockReceipts.rlp() );
    }
}

void State::safeCommitZeroBlockLegacyPartialTransactionReceipts() {
    if ( m_db_ptr ) {
        // As it was for zero block before 4.0.0 version
        m_db_ptr->setLegacyPartialTransactionReceipts( dev::bytes() );
    }
}


void State::safeSetAndCommitPartialTransactionReceipt(
    const dev::bytes& _receipt, dev::eth::BlockNumber _blockNumber, uint64_t _transactionIndex ) {
    if ( m_db_ptr ) {
        m_db_ptr->setPartialTransactionReceipt( _receipt, _blockNumber, _transactionIndex );
        m_db_ptr->commit();
    }
}

void State::safeSetLastExecutedTransactionHash( const dev::h256& _hash ) {
    if ( m_db_ptr ) {
        m_db_ptr->setLastExecutedTransactionHash( _hash );
    }
}

#ifdef FAIR
void State::safeSetLastRewardedBlockNumber( dev::eth::BlockNumber _blockNumber ) {
    if ( m_db_ptr ) {
        m_db_ptr->setLastRewardedBlockNumber( _blockNumber );
    }
}

dev::eth::BlockNumber State::getLastRewardedBlockNumber() {
    dev::eth::BlockNumber blockNumber = 0;
    if ( m_db_ptr ) {
        blockNumber = m_db_ptr->getLastRewardedBlockNumber();
    }
    return blockNumber;
}
#endif

void State::populateFrom( eth::AccountMap const& _map ) {
    for ( auto const& addressAccountPair : _map ) {
        const Address& address = addressAccountPair.first;
        const eth::Account& account = addressAccountPair.second;

        if ( account.isDirty() ) {
            if ( !account.isAlive() ) {
                throw logic_error( "Removing of accounts is not implemented" );
            } else {
                setNonce( address, account.nonce() );
                setBalance( address, account.balance() );
                for ( auto const& storageAddressValuePair : account.storageOverlay() ) {
                    const u256& storageAddress = storageAddressValuePair.first;
                    const u256& value = storageAddressValuePair.second;
                    setStorage( address, storageAddress, value );
                }

                if ( account.hasNewCode() ) {
                    setCode( address, account.code(), account.version() );
                }
#ifndef FAIR
                totalStorageUsed_ += currentStorageUsed_;
                updateStorageUsage();
#endif
            }
        }
    }
    commit( dev::eth::CommitBehaviour::KeepEmptyAccounts );
}

std::unordered_map< Address, u256 > State::addresses() const {
    SharedDBGuard lock( *this );

    std::unordered_map< Address, u256 > addresses;
    for ( auto const& h160StringPair : m_db_ptr->accounts() ) {
        Address const& address = h160StringPair.first;
        string const& rlpString = h160StringPair.second;
        RLP account( rlpString );
        u256 balance = account[1].toInt< u256 >();
        addresses[address] = balance;
    }
    for ( auto const& addressAccountPair : m_cache ) {
        addresses[addressAccountPair.first] = addressAccountPair.second.balance();
    }
    return addresses;
}

std::pair< State::AddressMap, h256 > State::addresses(
    const h256& _begin, size_t _maxResults ) const {
    // TODO: do not read all values from database;
    unordered_map< Address, u256 > balances = addresses();
    AddressMap addresses;
    h256 next;
    for ( auto const& pair : balances ) {
        Address const& address = pair.first;
        auto cache_ptr = m_cache.find( address );
        if ( cache_ptr != m_cache.end() ) {
            if ( !cache_ptr->second.isAlive() ) {
                continue;
            }
        }
        addresses[sha3( address )] = address;
    }
    addresses.erase( addresses.begin(), addresses.lower_bound( _begin ) );
    if ( addresses.size() > _maxResults ) {
        assert( numeric_limits< long >::max() >= long( _maxResults ) );
        auto next_ptr = std::next( addresses.begin(), static_cast< long >( _maxResults ) );
        next = next_ptr->first;
        addresses.erase( next_ptr, addresses.end() );
    }
    return { addresses, next };
}

u256 const& State::requireAccountStartNonce() const {
    if ( m_accountStartNonce == Invalid256 )
        BOOST_THROW_EXCEPTION( InvalidAccountStartNonceInState() );
    return m_accountStartNonce;
}

void State::noteAccountStartNonce( u256 const& _actual ) {
    if ( m_accountStartNonce == Invalid256 )
        m_accountStartNonce = _actual;
    else if ( m_accountStartNonce != _actual )
        BOOST_THROW_EXCEPTION( IncorrectAccountStartNonceInState() );
}

void State::removeEmptyAccounts() {
    for ( auto& i : m_cache )
        if ( i.second.isDirty() && i.second.isEmpty() )
            i.second.kill();
}

eth::Account const* State::account( Address const& _a ) const {
    return const_cast< State* >( this )->account( _a );
}

eth::Account* State::account( Address const& _address ) {
    auto it = m_cache.find( _address );
    if ( it != m_cache.end() )
        return &it->second;

    if ( m_nonExistingAccountsCache.count( _address ) || m_deletedAccounts.count( _address ) )
        return nullptr;

    // Populate basic info.
    bytes stateBack;
    {
        SharedDBGuard lock( *this );

        stateBack = asBytes( m_db_ptr->lookup( _address ) );
    }
    if ( stateBack.empty() ) {
        m_nonExistingAccountsCache.insert( _address );
        return nullptr;
    }

    clearCacheIfTooLarge();

    RLP state( stateBack );
    u256 nonce = state[0].toInt< u256 >();
    u256 balance = state[1].toInt< u256 >();
    h256 codeHash = state[2].toInt< u256 >();
#ifndef FAIR
    s256 storageUsed = state[3].toInt< s256 >();
#endif
    // version is 0 if absent from RLP
    auto const version = state[4] ? state[4].toInt< u256 >() : 0;

    auto i = m_cache.emplace( std::piecewise_construct, std::forward_as_tuple( _address ),
        std::forward_as_tuple( nonce, balance, dev::eth::StorageRoot( EmptyTrie ), codeHash,
            version, dev::eth::Account::Changedness::Unchanged
#ifndef FAIR
            ,
            storageUsed
#endif
            ) );
    m_unchangedCacheEntries.push_back( _address );
    return &i.first->second;
}

void State::clearCacheIfTooLarge() const {
    // TODO: Find a good magic number
    while ( m_unchangedCacheEntries.size() > 1000 ) {
        // Remove a random element
        // FIXME: Do not use random device as the engine. The random device should be only used to
        // seed other engine.
        size_t const randomIndex = std::uniform_int_distribution< size_t >(
            0, m_unchangedCacheEntries.size() - 1 )( dev::s_fixedHashEngine );

        Address const addr = m_unchangedCacheEntries[randomIndex];
        swap( m_unchangedCacheEntries[randomIndex], m_unchangedCacheEntries.back() );
        m_unchangedCacheEntries.pop_back();

        auto cacheEntry = m_cache.find( addr );
        if ( cacheEntry != m_cache.end() && !cacheEntry->second.isDirty() )
            m_cache.erase( cacheEntry );
    }
}

void State::commit( dev::eth::CommitBehaviour _commitBehaviour, int64_t _historicRootBlockNumber ) {
    LDB_CHECK( _historicRootBlockNumber >= 0 );

    if ( _commitBehaviour == dev::eth::CommitBehaviour::RemoveEmptyAccounts )
        removeEmptyAccounts();

    {
        LDB_CHECK( !m_isReadOnlySnapBasedState );

        boost::unique_lock< boost::shared_mutex > lock( *x_db_ptr );

        // First, as later transactions may have created new accounts at these addresses
        for ( auto const& address : m_deletedAccounts ) {
            m_db_ptr->kill( address );
            m_db_ptr->killAuxiliary( address, Auxiliary::CODE );
        }
        for ( auto const& [address, keys] : m_clearedStorage )
            for ( auto const& key : keys )
                m_db_ptr->insert( address, key, h256( 0 ) );

        for ( auto const& addressAccountPair : m_cache ) {
            const Address& address = addressAccountPair.first;
            const eth::Account& account = addressAccountPair.second;

            if ( account.isDirty() ) {
                if ( !account.isAlive() ) {
                    m_db_ptr->kill( address );
                    m_db_ptr->killAuxiliary( address, Auxiliary::CODE );

                    if ( StorageDestructionPatch::isEnabledInWorkingBlock() ) {
                        clearStorage( address );
                    }

                } else {
#ifndef FAIR
                    RLPStream rlpStream( 4 );

                    rlpStream << account.nonce() << account.balance() << u256( account.codeHash() )
                              << account.storageUsed();
#else
                    RLPStream rlpStream( 3 );

                    rlpStream << account.nonce() << account.balance() << u256( account.codeHash() );
#endif
                    auto rawValue = rlpStream.out();

                    m_db_ptr->insert( address, ref( rawValue ) );

                    for ( auto const& storageAddressValuePair : account.storageOverlay() ) {
                        const u256& storageAddress = storageAddressValuePair.first;
                        const u256& value = storageAddressValuePair.second;

                        m_db_ptr->insert( address, storageAddress, value );
                    }

                    if ( account.hasNewCode() ) {
                        m_db_ptr->insertAuxiliary(
                            address, ref( account.code() ), Auxiliary::CODE );
                    }
                }
            }
        }
#ifndef FAIR
        m_db_ptr->updateStorageUsage( totalStorageUsed_ );
#endif
        m_db_ptr->commit();
    }


#ifdef HISTORIC_STATE
    m_historicState.commitExternalChanges(
        m_cache, static_cast< uint64_t >( _historicRootBlockNumber ), m_deletedAccounts );
#endif

    m_changeLog.clear();
    m_deletedAccounts.clear();
    m_clearedStorage.clear();
    // normally we clear caches after commit, since the data goes to the db
    // during commit
    // for testeth GeneralState tests, though, there is no db connected to the
    // State , so we do not clear caches
    // since they play the role of the db
    if ( m_db_ptr->connected() ) {
        m_cache.clear();
        m_unchangedCacheEntries.clear();
    }
}


bool State::addressInUse( Address const& _id ) const {
    return !!account( _id );
}

bool State::accountNonemptyAndExisting( Address const& _address ) const {
    if ( eth::Account const* a = account( _address ) )
        return !a->isEmpty();
    else
        return false;
}

bool State::addressHasCode( Address const& _id ) const {
    if ( auto a = account( _id ) )
        return a->codeHash() != EmptySHA3;
    else
        return false;
}

u256 State::balance( Address const& _id ) const {
    if ( auto a = account( _id ) )
        return a->balance();
    else
        return m_initial_funds;
}

void State::incNonce( Address const& _addr ) {
    if ( eth::Account* a = account( _addr ) ) {
        auto oldNonce = a->nonce();
        a->incNonce();
        m_changeLog.emplace_back( _addr, oldNonce );
    } else
        // This is possible if a transaction has gas price 0.
        createAccount( _addr, eth::Account( requireAccountStartNonce() + 1, m_initial_funds ) );
}

void State::setNonce( Address const& _addr, u256 const& _newNonce ) {
    if ( eth::Account* a = account( _addr ) ) {
        auto oldNonce = a->nonce();
        a->setNonce( _newNonce );
        m_changeLog.emplace_back( _addr, oldNonce );
    } else
        // This is possible when a contract is being created.
        createAccount( _addr, eth::Account( _newNonce, m_initial_funds ) );
}

void State::addBalance( Address const& _id, u256 const& _amount ) {
    if ( eth::Account* a = account( _id ) ) {
        // Log empty account being touched. Empty touched accounts are cleared
        // after the transaction, so this event must be also reverted.
        // We only log the first touch (not dirty yet), and only for empty
        // accounts, as other accounts does not matter.
        // TODO: to save space we can combine this event with Balance by having
        //       Balance and Balance+Touch events.
        if ( !a->isDirty() && a->isEmpty() )
            m_changeLog.emplace_back( Change::Touch, _id );

        // Increase the account balance. This also is done for value 0 to mark
        // the account as dirty. Dirty account are not removed from the cache
        // and are cleared if empty at the end of the transaction.
        a->addBalance( _amount );
    } else
        createAccount( _id, eth::Account( requireAccountStartNonce(), m_initial_funds + _amount ) );

    if ( _amount )
        m_changeLog.emplace_back( Change::Balance, _id, _amount );
}

void State::subBalance( Address const& _addr, u256 const& _value ) {
    if ( _value == 0 )
        return;

    eth::Account* a = account( _addr );
    if ( !a || a->balance() < _value )
        // TODO: I expect this never happens.
        BOOST_THROW_EXCEPTION( eth::NotEnoughCash() );

    // Fall back to addBalance().
    addBalance( _addr, 0 - _value );
}

void State::setBalance( Address const& _addr, u256 const& _value ) {
    eth::Account* a = account( _addr );
    u256 original = a ? a->balance() : 0;

    // Fall back to addBalance().
    addBalance( _addr, _value - original );
}

void State::createContract( Address const& _address ) {
    createAccount( _address, { requireAccountStartNonce(), m_initial_funds } );
}

void State::createAccount( Address const& _address, eth::Account const&& _account ) {
    assert( !addressInUse( _address ) && "Account already exists" );
    m_cache[_address] = std::move( _account );
    m_nonExistingAccountsCache.erase( _address );
    m_changeLog.emplace_back( Change::Create, _address );
}

void State::kill( Address _addr ) {
    if ( auto a = account( _addr ) ) {
        a->kill();
        m_killedAccounts.insert( _addr );
    }
    // If the account is not in the db, nothing to kill.
}

void State::deleteKilledAccounts() {
    for ( auto const& address : m_killedAccounts ) {
        if ( StorageDestructionPatch::isEnabledInWorkingBlock() )
            for ( auto const& key : clearCachedStorage( address ) )
                m_clearedStorage[address].push_back( key );
        m_cache.erase( address );
        m_deletedAccounts.insert( address );
    }
    m_killedAccounts.clear();
#ifndef FAIR
    // Not for later transactions: the State copy after a commit per transaction drops them too
    resetStorageChanges();
#endif
}


std::map< h256, std::pair< u256, u256 > > State::storage( const Address& _contract ) const {
    SharedDBGuard lock( *this );
    return storage_WITHOUT_LOCK( _contract );
}


std::map< h256, std::pair< u256, u256 > > State::storage_WITHOUT_LOCK(
    const Address& _contract ) const {
    std::map< h256, std::pair< u256, u256 > > storage;
    if ( !m_clearedStorage.count( _contract ) ) {
        for ( auto const& addressValuePair : m_db_ptr->storage( _contract ) ) {
            u256 const& address = addressValuePair.first;
            u256 const& value = addressValuePair.second;
            storage[sha3( address )] = { address, value };
        }
    }
    for ( auto const& addressAccountPair : m_cache ) {
        Address const& accountAddress = addressAccountPair.first;
        eth::Account const& account = addressAccountPair.second;
        if ( account.isDirty() && accountAddress == _contract ) {
            for ( auto const& addressValuePair : account.storageOverlay() ) {
                storage[sha3( addressValuePair.first )] = addressValuePair;
            }
        }
    }

    cdebug << "Self-destruct cleared values:" << storage.size();

    return storage;
}

u256 State::getNonce( Address const& _addr ) const {
    if ( auto a = account( _addr ) )
        return a->nonce();
    else
        return m_accountStartNonce;
}

u256 State::storage( Address const& _id, u256 const& _key ) const {
    if ( eth::Account const* acc = account( _id ) ) {
        auto memoryIterator = acc->storageOverlay().find( _key );
        if ( memoryIterator != acc->storageOverlay().end() )
            return memoryIterator->second;

        memoryIterator = acc->originalStorageCache().find( _key );
        if ( memoryIterator != acc->originalStorageCache().end() )
            return memoryIterator->second;

        // Not in the storage cache - go to the DB.
        u256 value = storageInDB( _id, _key );
        acc->setStorageCache( _key, value );
        return value;
    } else
        return 0;
}

u256 State::storageInDB( Address const& _contract, u256 const& _key ) const {
    if ( m_clearedStorage.count( _contract ) )
        return 0;
    SharedDBGuard lock( *this );
    return m_db_ptr->lookup( _contract, _key );
}

void State::setStorage( Address const& _contract, u256 const& _key, u256 const& _value ) {
    dev::u256 _currentValue = storage( _contract, _key );

    m_changeLog.emplace_back( _contract, _key, _currentValue );
    m_cache[_contract].setStorage( _key, _value );

#ifndef FAIR
    int count = 0;

    if ( ( _value > 0 && _currentValue > 0 ) || ( _value == 0 && _currentValue == 0 ) ) {
        count = 0;
    } else {
        count = ( _value == 0 ? -1 : 1 );
    }

    storageUsage[_contract] += count * 32;
    currentStorageUsed_ += count * 32;

    if ( totalStorageUsed_ + currentStorageUsed_ > contractStorageLimit_ ) {
        BOOST_THROW_EXCEPTION( dev::StorageOverflow() << errinfo_comment( _contract.hex() ) );
    }
#endif
}

void State::clearStorageValue(
    Address const& _contract, u256 const& _key, u256 const& _currentValue ) {
    m_changeLog.emplace_back( _contract, _key, _currentValue );
    m_cache[_contract].setStorage( _key, 0 );

#ifndef FAIR
    int count;

    if ( _currentValue == 0 ) {
        count = 0;
    } else {
        count = -1;
    }

    storageUsage[_contract] += count * 32;
    currentStorageUsed_ += count * 32;
#endif
}

u256 State::originalStorageValue( Address const& _contract, u256 const& _key ) const {
    if ( Account const* acc = account( _contract ) ) {
        auto memoryPtr = acc->originalStorageCache().find( _key );
        if ( memoryPtr != acc->originalStorageCache().end() ) {
            return memoryPtr->second;
        }

        u256 value = storageInDB( _contract, _key );
        acc->setStorageCache( _key, value );
        return value;
    } else {
        return 0;
    }
}

void State::clearStorage( Address const& _contract ) {
    for ( auto const& key : clearCachedStorage( _contract ) ) {
        /* The corresponding key/value pair needs to be cleared in database
           Inserting ZERO deletes the key during commit
           at the end of transaction
           see OverlayDB::commitStorageValues()
        */
        h256 ZERO( 0 );
        m_db_ptr->insert( _contract, key, ZERO );
    }
}

std::vector< u256 > State::clearCachedStorage( Address const& _contract ) {
    // only clear storage if the storage used is not 0

    cdebug << "Self-destructing" << _contract;

    std::vector< u256 > keys;
    Account* acc = account( _contract );
#ifndef FAIR
    dev::s256 accStorageUsed = acc->storageUsed();

    if ( accStorageUsed == 0 && storageUsage[_contract] == 0 ) {
        return keys;
    }
#endif

    // clearStorage is called from functions that already hold a read
    // or write lock over the state Therefore, we can use
    // storage_WITHOUT_LOCK() here
    for ( auto const& hashPairPair : storage_WITHOUT_LOCK( _contract ) ) {
        auto const& key = hashPairPair.second.first;
        auto const& value = hashPairPair.second.first;
        // Set storage to zero in state cache
        clearStorageValue( _contract, key, value );
        // Set storage to zero in the account storage cache
        // we have lots of caches, some of them may be unneeded
        // will analyze this more in future releases
        acc->setStorageCache( key, 0 );
        keys.push_back( key );
    }

#ifndef FAIR
    totalStorageUsed_ -= ( accStorageUsed + storageUsage[_contract] );
    acc->updateStorageUsage( -accStorageUsed );
#endif
    return keys;
}

bytes const& State::code( Address const& _addr ) const {
    eth::Account const* a = account( _addr );
    if ( !a || a->codeHash() == EmptySHA3 )
        return NullBytes;

    if ( a->code().empty() ) {
        // Load the code from the backend.
        eth::Account* mutableAccount = const_cast< eth::Account* >( a );
        SharedDBGuard lock( *this );
        mutableAccount->noteCode( m_db_ptr->lookupAuxiliary( _addr, Auxiliary::CODE ) );
        eth::CodeSizeCache::instance().store( a->codeHash(), a->code().size() );
    }

    return a->code();
}

void State::setCode( Address const& _address, bytes&& _code, u256 const& _version ) {
    // rollback assumes that overwriting of the code never happens
    // (not allowed in contract creation logic in Executive)
    assert( !addressHasCode( _address ) );
    m_changeLog.emplace_back( _address, code( _address ) );
    m_cache[_address].setCode( std::move( _code ), _version );
}

void State::setCode( const Address& _address, const bytes& _code, u256 const& _version ) {
    setCode( _address, bytes( _code ), _version );
}

h256 State::codeHash( Address const& _a ) const {
    if ( eth::Account const* a = account( _a ) )
        return a->codeHash();
    else
        return EmptySHA3;
}

size_t State::codeSize( Address const& _a ) const {
    if ( eth::Account const* a = account( _a ) ) {
        if ( a->hasNewCode() )
            return a->code().size();
        auto& codeSizeCache = eth::CodeSizeCache::instance();
        h256 codeHash = a->codeHash();
        if ( codeSizeCache.contains( codeHash ) )
            return codeSizeCache.get( codeHash );
        else {
            size_t size = code( _a ).size();
            codeSizeCache.store( codeHash, size );
            return size;
        }
    } else
        return 0;
}

u256 State::version( const Address& _contract ) const {
    Account const* a = account( _contract );
    return a ? a->version() : 0;
}

size_t State::savepoint() const {
    return m_changeLog.size();
}

void State::rollback( size_t _savepoint ) {
    assert( _savepoint <= m_changeLog.size() );
    while ( _savepoint != m_changeLog.size() ) {
        auto& change = m_changeLog.back();
        eth::Account* account_ptr = this->account( change.address );
        assert( account_ptr );
        auto& account = *( account_ptr );

        // Public State API cannot be used here because it will add another
        // change log entry.
        switch ( change.kind ) {
        case Change::Storage:
#ifndef FAIR
            if ( ContractStoragePatch::isEnabledInWorkingBlock() ) {
                rollbackStorageChange( change, account );
            } else {
                account.setStorage( change.key, change.value );
            }
#else
            account.setStorage( change.key, change.value );
#endif
            break;
        case Change::StorageRoot:
            account.setStorageRoot( change.value );
            break;
        case Change::Balance:
            account.addBalance( 0 - change.value );
            break;
        case Change::Nonce:
            account.setNonce( change.value );
            break;
        case Change::Create:
            m_cache.erase( change.address );
            break;
        case Change::Code:
            account.resetCode();
            break;
        case Change::Touch:
            account.untouch();
            m_unchangedCacheEntries.emplace_back( change.address );
            break;
        }
        m_changeLog.pop_back();
    }
#ifndef FAIR
    clearFileStorageCache();

    if ( !ContractStoragePatch::isEnabledInWorkingBlock() ) {
        resetStorageChanges();
    }
#endif
}

void State::clearCaches() {
    clearAllCaches();
}

void State::clearAllCaches() {
    m_changeLog.clear();
    m_cache.clear();
    m_unchangedCacheEntries.clear();
    m_nonExistingAccountsCache.clear();
    m_killedAccounts.clear();
    m_deletedAccounts.clear();
    m_clearedStorage.clear();

#ifdef HISTORIC_STATE
    m_historicState.db().updateStorageUsage( m_historicState.db().storageUsed() );
#endif
}


State State::createStateCopyAndClearCaches() const {
    LDB_CHECK( !m_isReadOnlySnapBasedState );
    State stateCopy( *this );
    stateCopy.clearCaches();
    return stateCopy;
}


State State::createReadOnlySnapBasedCopy() const {
    LDB_CHECK( !m_isReadOnlySnapBasedState );
    State stateCopy = *this;
    stateCopy.m_isReadOnlySnapBasedState = true;
    stateCopy.clearAllCaches();
    // get the snap for the latest block
    LDB_CHECK( m_orig_db );
    stateCopy.m_orig_db = m_orig_db;
    stateCopy.m_snap = m_orig_db->getLastBlockSnap();
    LDB_CHECK( stateCopy.m_snap )
    // the state does not use any locking since it is based on db snapshot
    stateCopy.x_db_ptr = nullptr;
    stateCopy.m_db_ptr =
        make_shared< OverlayDB >( make_unique< batched_io::read_only_snap_based_batched_db >(
            stateCopy.m_orig_db, stateCopy.m_snap ) );
    return stateCopy;
}

bool State::connected() const {
    if ( m_db_ptr ) {
        return m_db_ptr->connected();
    }
    return false;
}

bool State::empty() const {
    if ( m_cache.empty() ) {
        if ( m_db_ptr ) {
            SharedDBGuard lock( *this );
            if ( m_db_ptr->empty() ) {
                return true;
            }
        } else {
            return true;
        }
    }
    return false;
}

bool State::ifShouldSkipExecution( uint64_t _chainId, const dev::h256& _hash ) {
    return txnsToSkipExecution.count( { _chainId, _hash.hex() } ) > 0;
}

uint64_t State::getGasUsedForSkippedTransaction( uint64_t _chainId, const dev::h256& _hash ) {
    return txnsToSkipExecution.at( { _chainId, _hash.hex() } );
}

std::pair< ExecutionResult, TransactionReceipt > State::execute( EnvInfo const& _envInfo,
    eth::ChainOperationParams const& _chainParams, Transaction const& _t, Permanence _p,
    OnOpFunc const& _onOp, int64_t _transactionIndex ) {
    m_killedAccounts.clear();

    // Create and initialize the executive. This will throw fairly cheaply and quickly if the
    // transaction is bad in any way.
    // HACK 0 here is for gasPrice
    // TODO Not sure that 1st 0 as timestamp is acceptable here

    // _t.sha3() is undefined for external calls
    auto currentTxnHash = _transactionIndex == -1 ? dev::h256( 0 ) : _t.sha3();
    Executive e( *this, _envInfo, _chainParams, 0, 0, !isStateCommitting( _p )
#ifdef BITE
                                                          ,
        dev::u256( _transactionIndex ), currentTxnHash
#endif
    );
    ( void ) currentTxnHash;
    ExecutionResult res;
    e.setResultRecipient( res );

#ifndef FAIR
    if ( _p == Permanence::Committed ) {
        bool isCacheEnabled =
            RevertableFSPatch::isEnabledWhen( _envInfo.committedBlockTimestamp() );
        resetOverlayFS( isCacheEnabled );
    }
#endif

    auto onOp = _onOp;
#if ETH_VMTRACE
    if ( !onOp )
        onOp = e.simpleTrace();
#endif
    u256 const startGasUsed = _envInfo.gasUsed();
    bool statusCodeTmp = false;
    if ( isStateCommitting( _p ) &&
         ifShouldSkipExecution( _chainParams.getChainId(), _t.sha3() ) ) {
        e.initialize( _t );
        e.execute();
        statusCodeTmp = false;
    } else {
        statusCodeTmp = executeTransaction( e, _t, onOp );
    }
    bool const statusCode = statusCodeTmp;

    std::string strRevertReason;
    if ( res.excepted == dev::eth::TransactionException::RevertInstruction ) {
        strRevertReason = skutils::eth::call_error_message_2_str( res.output );
        if ( strRevertReason.empty() )
            strRevertReason = "EVM revert instruction without description message";
        std::string strOut = "Error message from State::execute(): " + strRevertReason;
        BOOST_LOG( m_loggerDebug ) << strOut;
    }
#ifdef BITE
    if ( res.excepted == dev::eth::TransactionException::InvalidBITEAESData ) {
        strRevertReason = "Could not decrypt BITE transaction.";
        std::string strOut = "Error message from State::execute(): " + strRevertReason;
        BOOST_LOG( m_loggerDebug ) << strOut;
    }
#endif

#ifdef FAIR
    if ( res.excepted == dev::eth::TransactionException::UnsupportedDencunOpcode ) {
        strRevertReason =
            "Contract uses unsupported Dencun opcode. Please ensure it is compiled for EVM <= "
            "Shanghai";
        std::string strOut = "Error message from State::execute(): " + strRevertReason;
        BOOST_LOG( m_loggerDebug ) << strOut;
    }
#endif

    TransactionReceipt receipt =
        makeReceipt( statusCode, startGasUsed, e, _envInfo, _chainParams, _t, _p, strRevertReason );

    bool removeEmptyAccounts = false;
    switch ( _p ) {
    case Permanence::Reverted:
    case Permanence::CommittedWithoutState:
#ifndef FAIR
        resetStorageChanges();
#endif
        m_cache.clear();
        m_deletedAccounts.clear();
        m_clearedStorage.clear();
        break;
    case Permanence::Committed:
    case Permanence::BlockCommitted: {
#ifndef FAIR
        if ( account( _t.from() ) != nullptr && account( _t.from() )->code() == bytes() ) {
            totalStorageUsed_ += currentStorageUsed_;
            updateStorageUsage();
        }
#endif
        if ( _p == Permanence::Committed ) {
#ifndef FAIR
            m_fs_ptr->commit();
#endif
            // if we are committing we need to know transaction index in block since
            // to save the receipt
            LDB_CHECK( _transactionIndex >= 0 );
            m_db_ptr->setPartialTransactionReceipt( receipt.typedRlp(),
                ( dev::eth::BlockNumber ) _envInfo.number(), ( uint64_t ) _transactionIndex );

            // do a simple sanity check each millions transactions that we correctly
            // saved partial transaction receipt
            // at 1000 tps and 1 sec  block time this means that we are doing this roughly each 1000
            // blocks so we are not slowing down the system by doing a check
            static uint64_t sanityCheckCounter = 0;
            sanityCheckCounter++;
            if ( sanityCheckCounter % 1000000 == 0 ) {
                auto receipts = safePartialTransactionReceipts( _envInfo.number() );
                if ( receipts.back().typedRlp() != receipt.typedRlp() ) {
                    cerr << "Found incorrect deserialization of partial receipts at sanity check:"
                         << sanityCheckCounter << endl
                         << receipts.back() << endl
                         << receipt;
                }
            }
            removeEmptyAccounts = _envInfo.number() >= _chainParams.getEIP158ForkBlock();
            commit( removeEmptyAccounts ? dev::eth::CommitBehaviour::RemoveEmptyAccounts :
                                          dev::eth::CommitBehaviour::KeepEmptyAccounts,
                _envInfo.number() );
        } else if ( SingleCommitSelfDestructPatch::isEnabledWhen(
                        _envInfo.committedBlockTimestamp() ) ) {
            deleteKilledAccounts();
        }

        break;
    }
    case Permanence::Uncommitted:
#ifndef FAIR
        resetStorageChanges();
#endif
        break;
    }

    return make_pair( res, receipt );
}

TransactionReceipt State::makeReceipt( bool _statusCode, dev::u256 const& _startGasUsed,
    eth::Executive const& _executive, eth::EnvInfo const& _envInfo,
    eth::ChainOperationParams const& _chainParams, Transaction const& _t, Permanence _p,
    std::string const& _revertReason ) const {
    TransactionReceipt receipt = [&]() -> TransactionReceipt {
        if ( isStateCommitting( _p ) &&
             ifShouldSkipExecution( _chainParams.getChainId(), _t.sha3() ) ) {
            return TransactionReceipt( _statusCode,
                _startGasUsed +
                    getGasUsedForSkippedTransaction( _chainParams.getChainId(), _t.sha3() ),
                _executive.logs(), _revertReason );
        }

        if ( _envInfo.number() >= _chainParams.getByzantiumForkBlock() ) {
            return TransactionReceipt( _statusCode, _startGasUsed + _executive.gasUsed(),
                _executive.logs(), _revertReason );
        }

        return TransactionReceipt(
            EmptyTrie, _startGasUsed + _executive.gasUsed(), _executive.logs(), _revertReason );
    }();

    receipt.setTxType( static_cast< int >( _t.txType() ) );
    return receipt;
}

/// @returns true when normally halted; false when exceptionally halted; throws when internal VM
/// exception occurred.
bool State::executeTransaction(
    eth::Executive& _e, eth::Transaction const& _t, eth::OnOpFunc const& _onOp ) {
    size_t const savept = savepoint();
    try {
        _e.initialize( _t );

        if ( !_e.execute() )
            _e.go( _onOp );
        return _e.finalize();
    } catch ( dev::eth::RevertInstruction const& re ) {
        rollback( savept );
        throw;
    } catch ( Exception const& ) {
        rollback( savept );
        throw;
    }
}

#ifndef FAIR
void State::rollbackStorageChange( const Change& _change, eth::Account& _acc ) {
    dev::u256 _currentValue = storage( _change.address, _change.key );
    int count = 0;
    if ( ( _change.value > 0 && _currentValue > 0 ) ||
         ( _change.value == 0 && _currentValue == 0 ) ) {
        count = 0;
    } else {
        count = ( _change.value == 0 ? -1 : 1 );
    }
    storageUsage[_change.address] += count * 32;
    currentStorageUsed_ += count * 32;
    _acc.setStorage( _change.key, _change.value );
}

void State::updateStorageUsage() {
    for ( const auto& [_address, _value] : storageUsage ) {
        if ( auto a = account( _address ) )
            a->updateStorageUsage( _value );
    }
    resetStorageChanges();
}

dev::s256 State::storageUsed( const dev::Address& _addr ) const {
    if ( auto a = account( _addr ) ) {
        return a->storageUsed();
    } else {
        return 0;
    }
}
#endif

std::ostream& skale::operator<<( std::ostream& _out, State const& _s ) {
    _out << "--- Cache ---"
         << "\n";
    std::set< Address > d;
    for ( auto i : _s.m_cache )
        d.insert( i.first );

    for ( auto i : d ) {
        auto it = _s.m_cache.find( i );
        eth::Account* cache = it != _s.m_cache.end() ? &it->second : nullptr;
        assert( cache );

        if ( cache && !cache->isAlive() )
            _out << "XXX  " << i << "\n";
        else {
            string lead = " +   ";
            if ( cache )
                lead = " .   ";

            stringstream contout;

            if ( ( cache && cache->codeHash() == EmptySHA3 ) || ( !cache ) ) {
                std::map< u256, u256 > mem;
                std::set< u256 > back;
                std::set< u256 > delta;
                std::set< u256 > cached;
                if ( cache )
                    for ( auto const& j : cache->storageOverlay() ) {
                        if ( ( !mem.count( j.first ) && j.second ) ||
                             ( mem.count( j.first ) && mem.at( j.first ) != j.second ) ) {
                            mem[j.first] = j.second;
                            delta.insert( j.first );
                        } else if ( j.second )
                            cached.insert( j.first );
                    }
                if ( !delta.empty() )
                    lead = ( lead == " .   " ) ? "*.*  " : "***  ";

                contout << " @:";
                if ( cache && cache->hasNewCode() )
                    contout << " $" << toHex( cache->code() );
                else
                    contout << " $" << ( cache ? cache->codeHash() : dev::h256( 0 ) );

                for ( auto const& j : mem )
                    if ( j.second )
                        contout << "\n"
                                << ( delta.count( j.first ) ?
                                           back.count( j.first ) ? " *     " : " +     " :
                                       cached.count( j.first ) ? " .     " :
                                                                 "       " )
                                << std::hex << nouppercase << std::setw( 64 ) << j.first << ": "
                                << std::setw( 0 ) << j.second;
                    else
                        contout << "\n"
                                << "XXX    " << std::hex << nouppercase << std::setw( 64 )
                                << j.first << "";
            } else
                contout << " [SIMPLE]";
            _out << lead << i << ": " << std::dec << ( cache ? cache->nonce() : u256( 0 ) )
                 << " #:" << ( cache ? cache->balance() : u256( 0 ) ) << contout.str() << "\n";
        }
    }
    return _out;
}

void State::createReadOnlyStateDBSnap( uint64_t _blockNumber ) {
    LDB_CHECK( m_orig_db );
    m_orig_db->createBlockSnap( _blockNumber );
}
