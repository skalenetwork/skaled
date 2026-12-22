/*
    Copyright (C) 2026-present, SKALE Labs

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

#ifdef BITE

#include "BlockTransactionIndexes.h"

#include <libdevcore/Common.h>

#include <memory>

namespace dev {
namespace eth {
namespace patches {

namespace {

template < class Map >
std::shared_ptr< Map > rekey( const Map& _map, const std::vector< size_t >& _consensusIndexes ) {
    auto result = std::make_shared< Map >();
    for ( size_t blockIndex = 0; blockIndex < _consensusIndexes.size(); ++blockIndex ) {
        auto entry = _map.find( _consensusIndexes[blockIndex] );
        if ( entry != _map.end() )
            result->emplace( blockIndex, entry->second );
    }
    return result;
}

}  // namespace

DecryptedTransactions rekeyDecryptedTransactions(
    const DecryptedTransactions& _decrypted, const std::vector< size_t >& _consensusIndexes ) {
    CHECK_EXPRESSION( _decrypted.ctxTxsMap );
    CHECK_EXPRESSION( _decrypted.regularTxsMap );
    for ( size_t i = 1; i < _consensusIndexes.size(); ++i )
        CHECK_EXPRESSION( _consensusIndexes[i - 1] < _consensusIndexes[i] );

    return DecryptedTransactions( rekey( *_decrypted.ctxTxsMap, _consensusIndexes ),
        rekey( *_decrypted.regularTxsMap, _consensusIndexes ) );
}

}  // namespace patches
}  // namespace eth
}  // namespace dev

#endif  // BITE
