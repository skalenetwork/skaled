// Aleth: Ethereum C++ client, tools and libraries.
// Copyright 2013-2019 Aleth Authors.
// Licensed under the GNU General Public License, Version 3.

#pragma once

#include "HistoricAccount.h"
#include "SecureTrieDB.h"
#include <libdevcore/Common.h>
#include <libdevcore/OverlayDB.h>
#include <libdevcore/RLP.h>
#include <libdevcore/RotatingHistoricState.h>
#include <libethcore/BlockHeader.h>
#include <libethcore/Exceptions.h>
#include <libethereum/CodeSizeCache.h>
#include <libethereum/GasPricer.h>
#include <libethereum/Transaction.h>
#include <libethereum/TransactionReceipt.h>
#include <libevm/ExtVMFace.h>
#include <libskale/BaseState.h>
#include <libskale/Permanence.h>
#include <array>
#include <unordered_map>

namespace dev {

namespace test {
class ImportTest;
class StateLoader;
}  // namespace test


namespace eth {


class BlockChain;
class HistoricState;
class TransactionQueue;
struct VerifiedBlockRef;


DEV_SIMPLE_EXCEPTION( InvalidAccountStartNonceInState );
DEV_SIMPLE_EXCEPTION( IncorrectAccountStartNonceInState );

class SealEngineFace;
class AlethExecutive;

constexpr auto HISTORIC_STATE_DIR = "historic_state";
constexpr auto HISTORIC_ROOTS_DIR = "historic_roots";

class HistoricState {
    friend class ExtVM;
    friend class dev::test::ImportTest;
    friend class dev::test::StateLoader;
    friend class BlockChain;

public:
    using AddressMap = std::map< h256, Address >;

    /// Default constructor; creates with a blank database prepopulated with the genesis block.

    /// Basic state object from database.
    /// Use the default when you already have a database and you just want to make a State object
    /// which uses it. If you have no preexisting database then set BaseState to something other
    /// than BaseState::PreExisting in order to prepopulate the Trie.
    explicit HistoricState( u256 const& _accountStartNonce, s256 _maxHistoricStateDbSize,
        std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > > _db,
        std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > >
            _blockToStateRootDB,
        skale::BaseState _bs = skale::BaseState::PreExisting );

    /// Copy state object.
    HistoricState( HistoricState const& _s );

    /// Copy state object.
    HistoricState& operator=( HistoricState const& _s );

    /// Open a DB - useful for passing into the constructor & keeping for other states that are
    /// necessary.
    static std::pair< dev::OverlayDB, std::shared_ptr< dev::db::RotatingHistoricState > > openDB(
        boost::filesystem::path const& _path, h256 const& _genesisHash,
        WithExisting _we = WithExisting::Trust );
    dev::OverlayDB const& db() const { return m_db; }
    dev::OverlayDB& db() { return m_db; }

    /// @returns the set containing all addresses currently in use in Ethereum.
    /// @warning This is slowslowslow. Don't use it unless you want to lock the object for seconds
    /// or minutes at a time.
    /// @throws InterfaceNotSupported if compiled without ETH_FATDB.
    std::unordered_map< Address, u256 > addresses() const;

    /// @returns the map with maximum _maxResults elements containing hash->addresses and the next
    /// address hash. This method faster then addresses() const;
    std::pair< AddressMap, h256 > addresses( h256 const& _begin, size_t _maxResults ) const;

    /// Execute a given transaction.
    /// This will change the state accordingly.
    std::pair< ExecutionResult, TransactionReceipt > execute( EnvInfo const& _envInfo,
        eth::ChainOperationParams const& _chainParams, Transaction const& _t,
        skale::Permanence _p = skale::Permanence::Committed, OnOpFunc const& _onOp = OnOpFunc()
#ifdef BITE
                                                                 ,
        int64_t _transactionIndex = -1
#endif
    );

    /// Check if the address is in use.
    bool addressInUse( Address const& _address ) const;

    /// Check if the account exists in the state and is non empty (nonce > 0 || balance > 0 || code
    /// nonempty). These two notions are equivalent after EIP158.
    bool accountNonemptyAndExisting( Address const& _address ) const;

    /// Check if the address contains executable code.
    bool addressHasCode( Address const& _address ) const;

    /// Get an account's balance.
    /// @returns 0 if the address has never been used.
    u256 balance( Address const& _id ) const;

    /// Add some amount to balance.
    /// Will initialise the address if it has never been used.
    void addBalance( Address const& _id, u256 const& _amount );

    /// Subtract the @p _value amount from the balance of @p _addr account.
    /// @throws NotEnoughCash if the balance of the account is less than the
    /// amount to be subtrackted (also in case the account does not exist).
    void subBalance( Address const& _addr, u256 const& _value );

    /// Set the balance of @p _addr to @p _value.
    /// Will instantiate the address if it has never been used.
    void setBalance( Address const& _addr, u256 const& _value );

    /**
     * @brief Transfers "the balance @a _value between two accounts.
     * @param _from Account from which @a _value will be deducted.
     * @param _to Account to which @a _value will be added.
     * @param _value Amount to be transferred.
     */
    void transferBalance( Address const& _from, Address const& _to, u256 const& _value ) {
        subBalance( _from, _value );
        addBalance( _to, _value );
    }

    /// Get the root of the storage of an account.
    h256 storageRoot( Address const& _contract ) const;

    /// Get the value of a storage position of an account.
    /// @returns 0 if no account exists at that address.
    u256 storage( Address const& _contract, u256 const& _memory ) const;

    /// Set the value of a storage position of an account.
    void setStorage( Address const& _contract, u256 const& _location, u256 const& _value );

    /// Get the original value of a storage position of an account (before modifications saved in
    /// account cache).
    /// @returns 0 if no account exists at that address.
    u256 originalStorageValue( Address const& _contract, u256 const& _key ) const;

    /// Clear the storage root hash of an account to the hash of the empty trie.
    void clearStorage( Address const& _contract );

    /// Create a contract at the given address (with unset code and unchanged balance).
    void createContract( Address const& _address );

    /// Sets the code of the account. Must only be called during / after contract creation.
    void setCode( Address const& _address, bytes&& _code, u256 const& _version );

    /// Delete an account (used for processing selfdestructs).
    void kill( Address _a );

    /// Get the storage of an account.
    /// @note This is expensive. Don't use it unless you need to.
    /// @returns map of hashed keys to key-value pairs or empty map if no account exists at that
    /// address.
    std::map< h256, std::pair< u256, u256 > > storage( Address const& _contract ) const;

    /// Get the code of an account.
    /// @returns bytes() if no account exists at that address.
    /// @warning The reference to the code is only valid until the access to
    ///          other account. Do not keep it.
    bytes const& code( Address const& _addr ) const;

    /// Get the code hash of an account.
    /// @returns EmptySHA3 if no account exists at that address or if there is no code associated
    /// with the address.
    h256 codeHash( Address const& _contract ) const;

    /// Get the byte-size of the code of an account.
    /// @returns code(_contract).size(), but utilizes CodeSizeHash.
    size_t codeSize( Address const& _contract ) const;

    /// Get contract account's version.
    /// @returns 0 if no account exists at that address.
    u256 version( Address const& _contract ) const;

    /// Increament the account nonce.
    void incNonce( Address const& _id );

    /// Set the account nonce.
    void setNonce( Address const& _addr, u256 const& _newNonce );

    /// Get the account nonce -- the number of transactions it has sent.
    /// @returns 0 if the address has never been used.
    u256 getNonce( Address const& _addr ) const;

    /// The hash of the root of our state tree.
    GlobalRoot globalRoot() const { return GlobalRoot( m_state.root() ); }

    uint64_t globalRootBlockNumber() const { return m_state.rootBlockNumber(); }

    /// Deletes _deletedAccounts, then writes the dirty accounts of _cache.
    void commitExternalChanges( AccountMap const& _cache, uint64_t _rootBlockNumber = UINT64_MAX,
        AddressHash const& _deletedAccounts = {} );

    /// Resets any uncommitted changes to the cache.
    void setRoot( GlobalRoot const& _root, uint64_t _rootBlockNumber );

    // Sets root by reading the block number from DB

    void setRootByBlockNumber( uint64_t _blockNumber );

    /// Get the account start nonce. May be required.
    u256 const& accountStartNonce() const { return m_accountStartNonce; }
    u256 const& requireAccountStartNonce() const;
    // void noteAccountStartNonce(u256 const& _actual);

    /// Mark account as touched and keep it touched even in case of rollback
    void unrevertableTouch( Address const& _addr );

    /// Create a savepoint in the state changelog.
    /// @return The savepoint index that can be used in rollback() function.
    size_t savepoint() const;

    /// Revert all recent changes up to the given @p _savepoint savepoint.
    void rollback( size_t _savepoint );

    ChangeLog const& changeLog() const { return m_changeLog; }

    void saveRootForBlockNumber( uint64_t _blockNumber );

    void setRootFromDB();

    uint64_t getAndResetBlockCommitTime();

    void rotateDbsIfNeeded( uint64_t _timestamp );

private:
    /// Turns all "touched" empty accounts into non-alive accounts.
    void removeEmptyAccounts();

    /// Deletes the accounts killed by the transaction from the cache, so the next transactions of
    /// the block do not find them.
    void deleteKilledAccounts();

    /// @returns the account at the given address or a null pointer if it does not exist.
    /// The pointer is valid until the next access to the state or account.
    HistoricAccount const* account( Address const& _addr ) const;

    /// @returns the account at the given address or a null pointer if it does not exist.
    /// The pointer is valid until the next access to the state or account.
    HistoricAccount* account( Address const& _addr );

    /// Purges non-modified entries in m_cache if it grows too large.
    void clearCacheIfTooLarge() const;

    void createAccount( Address const& _address, HistoricAccount const&& _account );

    /// @returns true when normally halted; false when exceptionally halted; throws when internal VM
    /// exception occurred.
    bool executeTransaction( AlethExecutive& _e, Transaction const& _t, OnOpFunc const& _onOp );

    /// Clears all internal caches
    void clearAllCaches();

    /// Our overlay for the state tree.
    dev::OverlayDB m_db;
    /// Interface for rotating db for the state tree
    std::shared_ptr< dev::db::RotatingHistoricState > m_rotatingTreeDb;
    /// ClassicOverlayDB for the block id state root mapping
    dev::OverlayDB m_blockToStateRootDB;
    /// Interface for rotating db for the state root mapping
    std::shared_ptr< dev::db::RotatingHistoricState > m_rotatingRootsDb;

    /// Our state tree, as an ClassicOverlayDB DB.
    SecureTrieDB< Address, OverlayDB > m_state;
    /// Our address cache. This stores the states of each address that has (or at least might have)
    /// been changed.
    mutable std::unordered_map< Address, HistoricAccount > m_cache;
    /// Tracks entries in m_cache that can potentially be purged if it grows too large.
    mutable std::vector< Address > m_unchangedCacheEntries;
    /// Tracks addresses that are known to not exist.
    mutable std::set< Address > m_nonExistingAccountsCache;
    /// Accounts killed by the transaction being executed.
    AddressHash m_killedAccounts;
    /// Accounts deleted by earlier transactions of the block, still present in the trie.
    AddressHash m_deletedAccounts;

    /// Tracks addresses that were touched and should stay touched in case of rollback
    AddressHash m_unrevertablyTouched;

    u256 m_accountStartNonce;

    friend std::ostream& operator<<( std::ostream& _out, HistoricState const& _s );
    ChangeLog m_changeLog;

    uint64_t readLatestBlock();

    AddressHash commitExternalChangesIntoTrieDB(
        AccountMap const& _cache, SecureTrieDB< Address, OverlayDB >& _state );

    dev::s256 storageUsedTotal() const { return m_db.storageUsed(); }

    uint64_t m_totalTimeSpentInStateCommitsPerBlock = 0;

    dev::s256 m_maxHistoricStateDbSize = -1;

    /// Loggers
    static inline Logger m_loggerInfo{ createLogger( VerbosityInfo, "HistoricState" ) };
    static inline Logger m_loggerTrace{ createLogger( VerbosityTrace, "HistoricState" ) };
    static inline Logger m_loggerDebug{ createLogger( VerbosityDebug, "HistoricState" ) };
    static inline Logger m_loggerError{ createLogger( VerbosityError, "HistoricState" ) };
};

std::ostream& operator<<( std::ostream& _out, HistoricState const& _s );


}  // namespace eth
}  // namespace dev
