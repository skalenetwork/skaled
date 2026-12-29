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
 * @file State.h
 * @author Dmytro Stebaiev
 * @date 2018
 */

#pragma once

#include <array>
#include <queue>
#include <unordered_map>

#include <boost/optional.hpp>
#include <boost/thread/mutex.hpp>

#include <libethcore/Exceptions.h>
#include <libethereum/Account.h>
#include <libethereum/Executive.h>
#include <libethereum/Transaction.h>
#include <libethereum/TransactionReceipt.h>
#ifdef HISTORIC_STATE
#include <libhistoric/HistoricState.h>
#endif

#include "BaseState.h"
#include "OverlayDB.h"
#include "StateProgressLog.h"
#ifndef FAIR
#include "OverlayFS.h"
#endif
#include "Permanence.h"
#include <libdevcore/DBImpl.h>

#include <openssl/rand.h>
#include <boost/chrono/io/utility/to_string.hpp>


namespace std {
template <>
struct hash< boost::filesystem::path > {
    size_t operator()( const boost::filesystem::path& p ) const {
        return boost::filesystem::hash_value( p );
    }
};
}  // namespace std

namespace dev {
namespace eth {
class Executive;
}  // namespace eth
}  // namespace dev

namespace skale {

namespace error {
// Import-specific errinfos
using errinfo_uncleIndex = boost::error_info< struct tag_uncleIndex, unsigned >;
using errinfo_currentNumber = boost::error_info< struct tag_currentNumber, dev::u256 >;
using errinfo_uncleNumber = boost::error_info< struct tag_uncleNumber, dev::u256 >;
using errinfo_unclesExcluded = boost::error_info< struct tag_unclesExcluded, dev::h256Hash >;
using errinfo_block = boost::error_info< struct tag_block, dev::bytes >;
using errinfo_now = boost::error_info< struct tag_now, unsigned >;

using errinfo_transactionIndex = boost::error_info< struct tag_transactionIndex, unsigned >;

using errinfo_vmtrace = boost::error_info< struct tag_vmtrace, std::string >;
using errinfo_receipts = boost::error_info< struct tag_receipts, std::vector< dev::bytes > >;
using errinfo_transaction = boost::error_info< struct tag_transaction, dev::bytes >;
using errinfo_phase = boost::error_info< struct tag_phase, unsigned >;
using errinfo_required_LogBloom =
    boost::error_info< struct tag_required_LogBloom, dev::eth::LogBloom >;
using errinfo_got_LogBloom = boost::error_info< struct tag_get_LogBloom, dev::eth::LogBloom >;
using LogBloomRequirementError = boost::tuple< errinfo_required_LogBloom, errinfo_got_LogBloom >;

DEV_SIMPLE_EXCEPTION( InvalidAccountStartNonceInState );
DEV_SIMPLE_EXCEPTION( IncorrectAccountStartNonceInState );
DEV_SIMPLE_EXCEPTION( AttemptToWriteToStateInThePast );
DEV_SIMPLE_EXCEPTION( AttemptToReadFromStateInThePast );
DEV_SIMPLE_EXCEPTION( AttemptToWriteToNotLockedStateObject );
}  // namespace error


/// An atomic state changelog entry.
struct Change {
    enum Kind : int {
        /// Account balance changed. Change::value contains the amount the
        /// balance was increased by.
        Balance,

        /// Account storage was modified. Change::key contains the storage key,
        /// Change::value the storage value.
        Storage,

        /// Account storage root was modified.  Change::value contains the old
        /// account storage root.
        StorageRoot,

        /// Account nonce was changed.
        Nonce,

        /// Account was created (it was not existing before).
        Create,

        /// New code was added to an account (by "create" message execution).
        Code,

        /// Account was touched for the first time.
        Touch
    };

    Kind kind;             ///< The kind of the change.
    dev::Address address;  ///< Changed account address.
    dev::u256 value;       ///< Change value, e.g. balance, storage and nonce.
    dev::u256 key;         ///< Storage key. Last because used only in one case.
    dev::bytes oldCode;  ///< Code overwritten by CREATE, empty except in case of address collision.

    /// Helper constructor to make change log update more readable.
    Change( Kind _kind, dev::Address const& _addr, dev::u256 const& _value = 0 )
        : kind( _kind ), address( _addr ), value( _value ) {
        assert( _kind != Code );  // For this the special constructor needs to be used.
    }

    /// Helper constructor especially for storage change log.
    Change( dev::Address const& _addr, dev::u256 const& _key, dev::u256 const& _value )
        : kind( Storage ), address( _addr ), value( _value ), key( _key ) {}

    /// Helper constructor for nonce change log.
    Change( dev::Address const& _addr, dev::u256 const& _value )
        : kind( Nonce ), address( _addr ), value( _value ) {}

    /// Helper constructor especially for new code change log.
    Change( dev::Address const& _addr, dev::bytes const& _oldCode )
        : kind( Code ), address( _addr ), oldCode( _oldCode ) {}
};

using ChangeLog = std::vector< Change >;

/**
 * Model of an Skale state.
 *
 * Allows you to query the state of accounts as well as creating and modifying
 * accounts. It has built-in caching for various aspects of the state.
 *
 * # State Changelog
 *
 * Any atomic change to any account is registered and appended in the changelog.
 * In case some changes must be reverted, the changes are popped from the
 * changelog and undone. For possible atomic changes list @see Change::Kind.
 * The changelog is managed by savepoint(), rollback() and commit() methods.
 */
class State {
public:
    class SharedDBGuard {
        const State& m_state;


    public:
        explicit SharedDBGuard( const State& _state ) : m_state( _state ) {
            if ( m_state.m_isReadOnlySnapBasedState )
                return;
            if ( !m_state.x_db_ptr ) {
                throw std::logic_error( "Null pointer in SharedDBGuard" );
            };
            m_state.x_db_ptr->lock_shared();
        }

        ~SharedDBGuard() {
            if ( m_state.m_isReadOnlySnapBasedState )
                return;
            m_state.x_db_ptr->unlock_shared();
        }
    };


    using AddressMap = std::map< dev::h256, dev::Address >;

    /// Default constructor; creates with a blank database prepopulated with the genesis block.
    /// This constructor is currently used only in tests
    explicit State( dev::u256 const& _accountStartNonce )
        : State( _accountStartNonce, OverlayDB(),
#ifdef HISTORIC_STATE
              std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > >(
                  dev::OverlayDB(), std::shared_ptr< dev::db::RotatingHistoricState >() ),
              std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > >(
                  dev::OverlayDB(), std::shared_ptr< dev::db::RotatingHistoricState >() ),
#endif
              BaseState::Empty ) {
    }

    /// Basic state object from database.
    /// Use the default when you already have a database and you just want to make a State object
    /// which uses it. If you have no preexisting database then set BaseState to something other
    /// than BaseState::PreExisting in order to prepopulate the state.
    // This is called once in the client during the client creation
    explicit State( dev::u256 const& _accountStartNonce, boost::filesystem::path const& _dbPath,
        dev::h256 const& _genesis, BaseState _bs = BaseState::PreExisting,
        dev::u256 _initialFunds = 0
#ifndef FAIR
        ,
        dev::s256 _contractStorageLimit = 32
#endif
#ifdef HISTORIC_STATE
        ,
        dev::s256 _maxHistoricStateDbSize = -1
#endif
    );
    /// which uses it. If you have no preexisting database then set BaseState to something other

    // this conswtructor is used for tests
    // we need to create temp stattedb in the /tmp dir
    State()
        : State( dev::Invalid256, skale::OverlayDB(),
#ifdef HISTORIC_STATE
              std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > >(
                  dev::OverlayDB(), std::shared_ptr< dev::db::RotatingHistoricState >() ),
              std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > >(
                  dev::OverlayDB(), std::shared_ptr< dev::db::RotatingHistoricState >() ),
#endif
              BaseState::Empty ) {
    }

    /// Copy state object.
    State( State const& _s );

    /// Copy state object.
    State& operator=( State const& _s );

    State( State&& ) = default;

    State& operator=( State&& ) = default;

    dev::h256 safeLastExecutedTransactionHash();
    dev::eth::TransactionReceipts safePartialTransactionReceipts(
        dev::eth::BlockNumber _blockNumber );
    void safeRemoveLegacyPartialTransactionReceipts();

    void safeCommitLegacyPartialTransactionReceipts(
        const dev::eth::TransactionReceipts& _receipts );
    dev::eth::TransactionReceipts safeLegacyPartialTransactionReceipts();

    void safeRemoveAllPartialTransactionReceipts();
    void safeCommitZeroBlockLegacyPartialTransactionReceipts();


    void safeSetAndCommitPartialTransactionReceipt( const dev::bytes& _receipt,
        dev::eth::BlockNumber _blockNumber, uint64_t _transactionIndex );
    void safeSetLastExecutedTransactionHash( const dev::h256& _hash );

#ifdef FAIR
    /// Save last block for which rewards has been applied
    void safeSetLastRewardedBlockNumber( dev::eth::BlockNumber _blockNumber );
    /// Get last block for which rewards has been applied
    dev::eth::BlockNumber getLastRewardedBlockNumber();
#endif

    /// Populate the state from the given AccountMap. Just uses dev::eth::commit().
    void populateFrom( dev::eth::AccountMap const& _map );

    /// @returns the set containing all addresses currently in use in Ethereum.
    /// @warning This is slowslowslow. Don't use it unless you want to lock the object for seconds
    /// or minutes at a time.
    std::unordered_map< dev::Address, dev::u256 > addresses() const;

    /// @returns the map with maximum _maxResults elements containing hash->addresses and the next
    /// address hash.
    std::pair< AddressMap, dev::h256 > addresses(
        dev::h256 const& _begin, size_t _maxResults ) const;

    /// Check if the address is in use.
    bool addressInUse( dev::Address const& _address ) const;

    /// Check if the account exists in the state and is non empty (nonce > 0 || balance > 0 || code
    /// nonempty). These two notions are equivalent after EIP158.
    bool accountNonemptyAndExisting( dev::Address const& _address ) const;

    /// Check if the address contains executable code.
    bool addressHasCode( dev::Address const& _address ) const;

    /// Get an account's balance.
    /// @returns 0 if the address has never been used.
    dev::u256 balance( dev::Address const& _id ) const;

    /// Add some amount to balance.
    /// Will initialise the address if it has never been used.
    void addBalance( dev::Address const& _id, dev::u256 const& _amount );

    /// Subtract the @p _value amount from the balance of @p _addr account.
    /// @throws NotEnoughCash if the balance of the account is less than the
    /// amount to be subtrackted (also in case the account does not exist).
    void subBalance( dev::Address const& _addr, dev::u256 const& _value );

    /// Set the balance of @p _addr to @p _value.
    /// Will instantiate the address if it has never been used.
    void setBalance( dev::Address const& _addr, dev::u256 const& _value );

    /**
     * @brief Transfers "the balance @a _value between two accounts.
     * @param _from Account from which @a _value will be deducted.
     * @param _to Account to which @a _value will be added.
     * @param _value Amount to be transferred.
     */
    void transferBalance(
        dev::Address const& _from, dev::Address const& _to, dev::u256 const& _value ) {
        subBalance( _from, _value );
        addBalance( _to, _value );
    }

    /// Get the value of a storage position of an account.
    /// @returns 0 if no account exists at that address.
    dev::u256 storage( dev::Address const& _contract, dev::u256 const& _memory ) const;

    /// Set the value of a storage position of an account.
    void setStorage(
        dev::Address const& _contract, dev::u256 const& _location, dev::u256 const& _value );

    /// Clean storage at position of an account. Used in selfdestruct
    void clearStorageValue(
        dev::Address const& _contract, dev::u256 const& _location, dev::u256 const& _currentValue );

    /// Get the original value of a storage position of an account (before modifications saved in
    /// account cache).
    /// @returns 0 if no account exists at that address.
    dev::u256 originalStorageValue( dev::Address const& _contract, dev::u256 const& _key ) const;

    /// Clear the storage root hash of an account to the hash of the empty trie.
    void clearStorage( dev::Address const& _contract );

    /// Create a contract at the given address (with unset code and unchanged balance).
    void createContract( dev::Address const& _address );

    /// Sets the code of the account. Must only be called during / after contract creation.
    void setCode( dev::Address const& _address, dev::bytes&& _code, dev::u256 const& _version );

    /// Sets the code of the account.
    void setCode(
        dev::Address const& _address, const dev::bytes& _code, dev::u256 const& _version );

    /// Delete an account (used for processing suicides).
    void kill( dev::Address _a );

    /// Get the storage of an account.
    /// @note This is expensive. Don't use it unless you need to.
    /// @returns map of hashed keys to key-value pairs or empty map if no account exists at that
    /// address.
    std::map< dev::h256, std::pair< dev::u256, dev::u256 > > storage(
        dev::Address const& _contract ) const;

    /// Not thread safe version of storage() that does not hold any locks
    std::map< dev::h256, std::pair< dev::u256, dev::u256 > > storage_WITHOUT_LOCK(
        dev::Address const& _contract ) const;


    /// Get the code of an account.
    /// @returns bytes() if no account exists at that address.
    /// @warning The reference to the code is only valid until the access to
    ///          other account. Do not keep it.
    dev::bytes const& code( dev::Address const& _addr ) const;

    /// Get the code hash of an account.
    /// @returns EmptySHA3 if no account exists at that address or if there is no code associated
    /// with the address.
    dev::h256 codeHash( dev::Address const& _contract ) const;

    /// Get the byte-size of the code of an account.
    /// @returns code(_contract).size(), but utilizes CodeSizeHash.
    size_t codeSize( dev::Address const& _contract ) const;

    /// Get contract account's version.
    /// @returns 0 if no account exists at that address.
    dev::u256 version( dev::Address const& _contract ) const;

    /// Increament the account nonce.
    void incNonce( dev::Address const& _id );

    /// Set the account nonce.
    void setNonce( dev::Address const& _addr, dev::u256 const& _newNonce );

    /// Get the account nonce -- the number of transactions it has sent.
    /// @returns 0 if the address has never been used.
    dev::u256 getNonce( dev::Address const& _addr ) const;

    /// Commit all changes waiting in the address cache to the DB.
    /// @param _commitBehaviour whether or not to remove empty accounts during commit.
    /// @param _historicRootBlockNumber non-negative block that produced the historic-state root.

    void commit(
        dev::eth::CommitBehaviour _commitBehaviour = dev::eth::CommitBehaviour::RemoveEmptyAccounts,
        int64_t _historicRootBlockNumber = 0 );

    /// Execute a given transaction.
    /// This will change the state accordingly.
    std::pair< dev::eth::ExecutionResult, dev::eth::TransactionReceipt > execute(
        dev::eth::EnvInfo const& _envInfo, dev::eth::ChainOperationParams const& _chainParams,
        dev::eth::Transaction const& _t, Permanence _p = Permanence::Committed,
        dev::eth::OnOpFunc const& _onOp = dev::eth::OnOpFunc(), int64_t _transactionIndex = -1 );

    /// Get the account start nonce. May be required.
    dev::u256 const& accountStartNonce() const { return m_accountStartNonce; }
    dev::u256 const& requireAccountStartNonce() const;
    void noteAccountStartNonce( dev::u256 const& _actual );

    /// Create a savepoint in the state changelog.	///
    /// @return The savepoint index that can be used in rollback() function.
    size_t savepoint() const;

    /// Revert all recent changes up to the given @p _savepoint savepoint.
    void rollback( size_t _savepoint );

    ChangeLog const& changeLog() const { return m_changeLog; }

    /// Create State copy with cleared cache to modify data.
    State createStateCopyAndClearCaches() const;

    /// Create State copy based on LevedlDB snaps that does not use any locking
    State createReadOnlySnapBasedCopy() const;

    /**
     * @brief connected returns true if state is connected to database
     */
    bool connected() const;

    /// Check if state is empty
    bool empty() const;

    bool isReadOnlySnapBasedState() const { return m_isReadOnlySnapBasedState; }

    dev::db::DBImpl* getOriginalDb() const { return m_orig_db.get(); }

    const boost::filesystem::path& getDataDir() const { return m_dataDir; }

    std::shared_ptr< StateProgressLog > getProgressLog() const { return m_progressLog; }

#ifndef FAIR
    void resetStorageChanges() {
        storageUsage.clear();
        currentStorageUsed_ = 0;
    }

    dev::s256 storageUsed( const dev::Address& _addr ) const;

    dev::s256 storageUsedTotal() const {
        SharedDBGuard( *this );
        return m_db_ptr->storageUsed();
    }

    void setStorageLimit( const dev::s256& _contractStorageLimit ) {
        contractStorageLimit_ = _contractStorageLimit;
    };  // only for tests
#endif

    void createReadOnlyStateDBSnap( uint64_t _blockNumber );

private:
    void clearCaches();

    explicit State( dev::u256 const& _accountStartNonce, skale::OverlayDB const& _db,
#ifdef HISTORIC_STATE
        std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > > const&
            _historicDb,
        std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > > const&
            _historicBlockToStateRootDb,
#endif
        BaseState _bs = BaseState::PreExisting, dev::u256 _initialFunds = 0
#ifndef FAIR
        ,
        dev::s256 _contractStorageLimit = 32
#endif
#ifdef HISTORIC_STATE
        ,
        dev::s256 _maxHistoricStateDbSize = -1
#endif
    );

    /// Open a DB - useful for passing into the constructor & keeping for other states that are
    /// necessary.
    OverlayDB openDB( boost::filesystem::path const& _path, dev::h256 const& _genesisHash,
        dev::WithExisting _we = dev::WithExisting::Trust );

    /// Turns all "touched" empty accounts into non-alive accounts.
    void removeEmptyAccounts();

    /// Deletes the accounts killed by the transaction from the cache, so the next transactions of
    /// the block do not find them. commit() deletes them from the DB.
    void deleteKilledAccounts();

    /// Clears the account storage in the cache.
    /// @returns the storage keys to clear in the DB.
    std::vector< dev::u256 > clearCachedStorage( dev::Address const& _contract );

    /// @returns the storage value in the DB, 0 if a deleted account's storage is cleared.
    dev::u256 storageInDB( dev::Address const& _contract, dev::u256 const& _key ) const;

    /// @returns the account at the given address or a null pointer if it does not exist.
    /// The pointer is valid until the next access to the state or account.
    dev::eth::Account const* account( dev::Address const& _addr ) const;

    /// @returns the account at the given address or a null pointer if it does not exist.
    /// The pointer is valid until the next access to the state or account.
    dev::eth::Account* account( dev::Address const& _addr );

    /// Purges non-modified entries in m_cache if it grows too large.
    void clearCacheIfTooLarge() const;

    void createAccount( dev::Address const& _address, dev::eth::Account const&& _account );

    /// @returns true when normally halted; false when exceptionally halted; throws when internal VM
    /// exception occurred.
    bool executeTransaction(
        dev::eth::Executive& _e, dev::eth::Transaction const& _t, dev::eth::OnOpFunc const& _onOp );

#ifndef FAIR
    void rollbackStorageChange( const Change& _change, dev::eth::Account& _acc );

    void updateStorageUsage();


    void clearFileStorageCache() {
        if ( m_fs_ptr ) {
            m_fs_ptr->reset();
        }
    };
#endif

    static bool ifShouldSkipExecution( uint64_t _chainId, const dev::h256& _hash );

    static uint64_t getGasUsedForSkippedTransaction( uint64_t _chainId, const dev::h256& _hash );

    dev::eth::TransactionReceipt makeReceipt( bool _statusCode, dev::u256 const& _startGasUsed,
        dev::eth::Executive const& _executive, dev::eth::EnvInfo const& _envInfo,
        dev::eth::ChainOperationParams const& _chainParams, dev::eth::Transaction const& _t,
        Permanence _p, std::string const& _revertReason ) const;

public:
#ifdef HISTORIC_STATE
    void populateHistoricStateFromSkaleState();
    void populateHistoricStateBatchFromSkaleState(
        std::unordered_map< dev::Address, dev::u256 >& _allAccountAddresses,
        uint64_t _batchNumber );
#endif

private:
    enum Auxiliary { CODE = 1 };

    std::shared_ptr< boost::shared_mutex > x_db_ptr;
    std::shared_ptr< OverlayDB > m_db_ptr;  ///< Our overlay for the state.
#ifndef FAIR
    std::shared_ptr< OverlayFS > m_fs_ptr;  ///< Our overlay for the file system operations.
#endif
    std::shared_ptr< dev::db::DBImpl > m_orig_db;
    mutable std::unordered_map< dev::Address, dev::eth::Account > m_cache;  ///< Our address cache.
                                                                            ///< This stores the
                                                                            ///< states of each
                                                                            ///< address that has
                                                                            ///< (or at least might
                                                                            ///< have) been changed.
    mutable std::vector< dev::Address > m_unchangedCacheEntries;  ///< Tracks entries in m_cache
                                                                  ///< that can potentially be
                                                                  ///< purged if it grows too large.
    mutable std::set< dev::Address > m_nonExistingAccountsCache;  ///< Tracks addresses that are
                                                                  ///< known to not exist.
    /// Accounts killed by the transaction being executed.
    dev::AddressHash m_killedAccounts;
    /// Accounts deleted by earlier transactions of the block that commit() has to delete.
    dev::AddressHash m_deletedAccounts;
    /// Storage keys of deleted accounts that commit() has to clear.
    std::unordered_map< dev::Address, std::vector< dev::u256 > > m_clearedStorage;
    dev::u256 m_accountStartNonce;

    friend std::ostream& operator<<( std::ostream& _out, State const& _s );
    ChangeLog m_changeLog;

    dev::u256 m_initial_funds = 0;

#ifndef FAIR
    dev::s256 contractStorageLimit_ = 0;
    std::map< dev::Address, dev::s256 > storageUsage;
    dev::s256 totalStorageUsed_ = 0;
    dev::s256 currentStorageUsed_ = 0;
#endif
    // if the state is based on a LevelDB snap, the instance of the snap goes here
    std::shared_ptr< dev::db::LevelDBSnap > m_snap = nullptr;
    bool m_isReadOnlySnapBasedState = false;

    boost::filesystem::path m_dataDir;
    std::shared_ptr< StateProgressLog > m_progressLog;

    /// Loggers
    mutable dev::Logger m_loggerDebug{ dev::createLogger( dev::VerbosityDebug, "State" ) };
    mutable dev::Logger m_loggerInfo{ dev::createLogger( dev::VerbosityInfo, "State" ) };
    mutable dev::Logger m_loggerWarning{ dev::createLogger( dev::VerbosityWarning, "State" ) };
    mutable dev::Logger m_loggerError{ dev::createLogger( dev::VerbosityError, "State" ) };

#ifdef HISTORIC_STATE
    dev::eth::HistoricState m_historicState;

public:
    /// Get the backing state object.
    dev::eth::HistoricState& mutableHistoricState() { return m_historicState; }

    dev::eth::AccountMap getBatchOfAccounts(
        std::unordered_map< dev::Address, dev::u256 >& _allAccountAddresses,
        uint64_t _batchNumber );
#endif

    static const std::map< std::pair< uint64_t, std::string >, uint64_t > txnsToSkipExecution;

public:
    std::shared_ptr< batched_io::db_face > db() {
        std::shared_ptr< batched_io::db_face > pDB;
        if ( m_db_ptr )
            pDB = m_db_ptr->db();
        return pDB;
    }
#ifndef FAIR
    std::shared_ptr< OverlayFS > fs() { return m_fs_ptr; }
    void resetOverlayFS( bool _enableCache ) {
        m_fs_ptr = std::make_shared< OverlayFS >( _enableCache );
    }
#endif

    void clearAllCaches();
};

std::ostream& operator<<( std::ostream& _out, State const& _s );

}  // namespace skale
