#pragma once

#include <libdevcore/Address.h>
#include <libdevcore/Common.h>

#include <map>
#include <set>
#include <utility>
#include <vector>

namespace dev {
namespace eth {
/// A set whose insertions can be undone back to a savepoint.
template < class T >
class JournaledSet {
public:
    std::pair< typename std::set< T >::iterator, bool > insert( T const& _value ) {
        auto const result = m_values.insert( _value );
        if ( result.second )
            m_inserted.push_back( _value );
        return result;
    }
    size_t count( T const& _value ) const { return m_values.count( _value ); }
    size_t size() const { return m_values.size(); }
    bool empty() const { return m_values.empty(); }

    size_t savepoint() const { return m_inserted.size(); }
    void rollback( size_t _savepoint ) {
        for ( ; m_inserted.size() > _savepoint; m_inserted.pop_back() )
            m_values.erase( m_inserted.back() );
    }

private:
    std::set< T > m_values;
    std::vector< T > m_inserted;
};

/// The accessed addresses and storage keys of a transaction (EIP-2929), shared by all its frames.
/// A reverted frame rolls back to its savepoint, undoing only what was added after it.
struct AccessSets {
    struct Savepoint {
        size_t addresses = 0;
        size_t storageKeys = 0;
    };

    Savepoint savepoint() const {
        return { accessedAddresses.savepoint(), accessedStorageKeys.savepoint() };
    }
    void rollback( Savepoint const& _savepoint ) {
        accessedAddresses.rollback( _savepoint.addresses );
        accessedStorageKeys.rollback( _savepoint.storageKeys );
    }

    JournaledSet< Address > accessedAddresses;
    JournaledSet< std::pair< Address, u256 > > accessedStorageKeys;
};

/// EIP-1153 storage that lives for one transaction. Writes are journaled, so rolling back to a
/// savepoint undoes the writes of a reverted frame without copying the storage.
class TransientStorage {
public:
    u256 load( Address const& _address, u256 const& _key ) const;
    void store( Address const& _address, u256 const& _key, u256 const& _value );
    size_t savepoint() const { return m_journal.size(); }
    void rollback( size_t _savepoint );

private:
    using Slot = std::pair< Address, u256 >;

    void set( Slot const& _slot, u256 const& _value );

    std::map< Slot, u256 > m_values;
    std::vector< std::pair< Slot, u256 > > m_journal;  ///< Written slots and their previous values
};

/// What a transaction keeps only until it ends, shared by all its frames: its transient storage
/// (EIP-1153) and created contracts (EIP-6780). A reverted frame rolls back to its savepoint.
struct TransactionScopedState {
    struct Savepoint {
        size_t storage = 0;
        size_t createdContracts = 0;
    };

    Savepoint savepoint() const { return { storage.savepoint(), createdContracts.savepoint() }; }
    void rollback( Savepoint const& _savepoint ) {
        storage.rollback( _savepoint.storage );
        createdContracts.rollback( _savepoint.createdContracts );
    }

    TransientStorage storage;
    JournaledSet< Address > createdContracts;
};
}  // namespace eth
}  // namespace dev
