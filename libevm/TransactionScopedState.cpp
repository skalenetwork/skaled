#include "TransactionScopedState.h"

namespace dev {
namespace eth {
u256 TransientStorage::load( Address const& _address, u256 const& _key ) const {
    auto const it = m_values.find( { _address, _key } );
    return it == m_values.end() ? 0 : it->second;
}

void TransientStorage::store( Address const& _address, u256 const& _key, u256 const& _value ) {
    Slot const slot{ _address, _key };
    m_journal.emplace_back( slot, load( _address, _key ) );
    set( slot, _value );
}

void TransientStorage::rollback( size_t _savepoint ) {
    while ( m_journal.size() > _savepoint ) {
        set( m_journal.back().first, m_journal.back().second );
        m_journal.pop_back();
    }
}

void TransientStorage::set( Slot const& _slot, u256 const& _value ) {
    if ( _value )
        m_values[_slot] = _value;
    else
        m_values.erase( _slot );
}
}  // namespace eth
}  // namespace dev
