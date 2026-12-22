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

#pragma once

#ifdef BITE

#include <libconsensus/node/ConsensusTypes.h>

#include <cstddef>
#include <vector>

namespace dev {
namespace eth {
namespace patches {

/// Consensus keys the decrypted maps by the index of each transaction in the consensus list.
/// When skaled leaves some of them out of the list it imports, the indexes in that list differ.
/// _consensusIndexes[i] is the consensus index of the transaction at index i of the imported
/// list, in increasing order. Returns maps that hold, for each index i, the entry of
/// _consensusIndexes[i] if there is one. Entries of transactions left out are dropped.
DecryptedTransactions rekeyDecryptedTransactions(
    const DecryptedTransactions& _decrypted, const std::vector< size_t >& _consensusIndexes );

}  // namespace patches
}  // namespace eth
}  // namespace dev

#endif  // BITE
