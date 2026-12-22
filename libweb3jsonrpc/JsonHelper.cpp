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
/** @file JsonHelper.cpp
 * @authors:
 *   Gav Wood <i@gavwood.com>
 * @date 2014
 */

#include "JsonHelper.h"

#include <jsonrpccpp/common/exception.h>
#include <libethcore/CommonJS.h>
#include <libethcore/SealEngine.h>
#include <libethereum/Client.h>
#include <libethereum/SchainPatch.h>

using namespace std;
using namespace dev;
using namespace eth;

namespace dev {

Json::Value toJson( unordered_map< u256, u256 > const& _storage ) {
    Json::Value res( Json::objectValue );
    for ( auto i : _storage )
        res[toJS( i.first )] = toJS( i.second );
    return res;
}

Json::Value toJson( map< h256, pair< u256, u256 > > const& _storage ) {
    Json::Value res( Json::objectValue );
    for ( auto i : _storage )
        res[toJS( u256( i.second.first ) )] = toJS( i.second.second );
    return res;
}

Json::Value toJson( Address const& _address ) {
    return toJS( _address );
}

// ////////////////////////////////////////////////////////////////////////////////
// eth
// ////////////////////////////////////////////////////////////////////////////////

namespace eth {

Json::Value toJson( dev::eth::BlockHeader const& _bi, SealEngineFace* _sealer ) {
    Json::Value res;
    if ( _bi ) {
        DEV_IGNORE_EXCEPTIONS( res["hash"] = toJS( _bi.hash() ) );
        res["parentHash"] = toJS( _bi.parentHash() );
        res["sha3Uncles"] = toJS( _bi.sha3Uncles() );
        res["author"] = toJS( _bi.author() );
        res["stateRoot"] = toJS( _bi.stateRoot() );
        res["transactionsRoot"] = toJS( _bi.transactionsRoot() );
        res["receiptsRoot"] = toJS( _bi.receiptsRoot() );
        res["number"] = toJS( _bi.number() );
        res["gasUsed"] = toJS( _bi.gasUsed() );
        res["gasLimit"] = toJS( _bi.gasLimit() );
        res["extraData"] = toJS( _bi.extraData() );
        res["logsBloom"] = toJS( _bi.logBloom() );
        res["timestamp"] = toJS( _bi.timestamp() );
        // TODO: remove once JSONRPC spec is updated to use "author" over "miner".
        res["miner"] = toJS( _bi.author() );
        if ( _sealer )
            for ( auto const& i : _sealer->jsInfo( _bi ) )
                res[i.first] = i.second;
    }
    return res;
}

Json::Value toJson( dev::eth::Transaction const& _t, std::pair< h256, unsigned > _location,
    BlockNumber _blockNumber ) {
    Json::Value res;
    if ( _t ) {
        res["hash"] = toJS( _t.sha3() );
        res["input"] = toJS( _t.data() );
        res["to"] = _t.isCreation() ? Json::Value() : toJS( _t.receiveAddress() );
        res["from"] = toJS( _t.safeSender() );
        res["gas"] = toJS( _t.gas() );
        res["gasPrice"] = toJS( _t.gasPrice() );
        res["nonce"] = toJS( _t.nonce() );
        res["value"] = toJS( _t.value() );
        res["blockHash"] = toJS( _location.first );
        res["transactionIndex"] = toJS( _location.second );
        res["blockNumber"] = toJS( _blockNumber );
        if ( _t.txType() == dev::eth::TransactionType::Legacy ) {
            if ( _t.isReplayProtected() )
                res["v"] = toJS( 2 * _t.chainId() + 35 + _t.signature().v );
            else
                res["v"] = toJS( 27 + _t.signature().v );
        } else
            res["v"] = toJS( _t.signature().v );
        res["r"] = toJS( _t.signature().r );
        res["s"] = toJS( _t.signature().s );
        res["type"] = toJS( int( _t.txType() ) );
        if ( _t.txType() != dev::eth::TransactionType::Legacy ) {
            res["chainId"] = toJS( _t.chainId() );
            res["yParity"] = toJS( _t.signature().v );
            res["accessList"] = Json::Value( Json::arrayValue );
            for ( const auto& d : _t.accessList() ) {
                auto list = RLP( d );
                Json::Value accessList;
                accessList["address"] = dev::toHexPrefixed( list[0].toBytes() );
                accessList["storageKeys"] = Json::Value( Json::arrayValue );
                for ( const auto& k : list[1].toList() ) {
                    accessList["storageKeys"].append( dev::toHexPrefixed( k.toBytes() ) );
                }
                res["accessList"].append( accessList );
            }
            if ( _t.txType() == dev::eth::TransactionType::Type2 ) {
                res["maxPriorityFeePerGas"] = toJS( _t.maxPriorityFeePerGas() );
                res["maxFeePerGas"] = toJS( _t.maxFeePerGas() );
            }
        }
    }
    return res;
}

Json::Value toJson( dev::eth::BlockHeader const& _bi, BlockDetails const& _bd,
    UncleHashes const& _us, Transactions const& _ts, SealEngineFace* _face,
    std::optional< u256 > _baseFeePerGas ) {
    Json::Value res = toJson( _bi, _face );
    if ( _bi ) {
        res["totalDifficulty"] = toJS( _bd.totalDifficulty );
        res["size"] = toJS( _bd.blockSizeBytes );
        res["uncles"] = Json::Value( Json::arrayValue );
        if ( _bi.number() > 0 && _baseFeePerGas )
            res["baseFeePerGas"] = toJS( *_baseFeePerGas );
        for ( h256 h : _us )
            res["uncles"].append( toJS( h ) );
        res["transactions"] = Json::Value( Json::arrayValue );
        for ( unsigned i = 0; i < _ts.size(); i++ )
            res["transactions"].append(
                toJson( _ts[i], std::make_pair( _bi.hash(), i ), ( BlockNumber ) _bi.number() ) );
    }
    return res;
}

Json::Value toJson( dev::eth::BlockHeader const& _bi, BlockDetails const& _bd,
    UncleHashes const& _us, TransactionHashes const& _ts, SealEngineFace* _face,
    std::optional< u256 > _baseFeePerGas ) {
    Json::Value res = toJson( _bi, _face );
    if ( _bi ) {
        res["totalDifficulty"] = toJS( _bd.totalDifficulty );
        res["size"] = toJS( _bd.blockSizeBytes );
        res["uncles"] = Json::Value( Json::arrayValue );
        if ( _bi.number() > 0 && _baseFeePerGas )
            res["baseFeePerGas"] = toJS( *_baseFeePerGas );
        for ( h256 h : _us )
            res["uncles"].append( toJS( h ) );
        res["transactions"] = Json::Value( Json::arrayValue );
        for ( h256 const& t : _ts )
            res["transactions"].append( toJS( t ) );
    }
    return res;
}

Json::Value toJson( dev::eth::TransactionSkeleton const& _t ) {
    Json::Value res;
    res["to"] = _t.creation ? Json::Value() : toJS( _t.to );
    res["from"] = toJS( _t.from );
    res["gas"] = toJS( _t.gas );
    res["gasPrice"] = toJS( _t.gasPrice );
    res["value"] = toJS( _t.value );
    res["data"] = toJS( _t.data, 32 );
    return res;
}

Json::Value toJson( dev::eth::TransactionReceipt const& _t ) {
    Json::Value res;
    if ( _t.hasStatusCode() )
        res["status"] = toString0x< uint8_t >( _t.statusCode() );
    else
        res["stateRoot"] = toJS( _t.stateRoot() );
    res["gasUsed"] = toJS( _t.cumulativeGasUsed() );
    res["bloom"] = toJS( _t.bloom() );
    res["log"] = dev::toJson( _t.log() );

    std::string strRevertReason = _t.getRevertReason();
    if ( !strRevertReason.empty() )
        res["revertReason"] = strRevertReason;
    return res;
}

Json::Value toJson( dev::eth::LocalisedTransactionReceipt const& _t ) {
    Json::Value res;

    res["from"] = toJS( _t.from() );
    res["to"] = toJS( _t.to() );

    res["transactionHash"] = toJS( _t.hash() );
    res["transactionIndex"] = toJS( _t.transactionIndex() );
    res["blockHash"] = toJS( _t.blockHash() );
    res["blockNumber"] = toJS( _t.blockNumber() );
    res["cumulativeGasUsed"] = toJS( _t.cumulativeGasUsed() );
    res["gasUsed"] = toJS( _t.gasUsed() );

    // The "contractAddress" field must be null for all types of trasactions but contract deployment
    // ones. The contract deployment transaction is special because it's the only type of
    // transaction with "to" filed set to null.
    dev::Address contractAddress = _t.contractAddress();
    if ( contractAddress == dev::Address( 0 ) )
        res["contractAddress"] = Json::Value::nullRef;
    else
        res["contractAddress"] = toJS( contractAddress );

    res["logs"] = dev::toJson( _t.localisedLogs() );
    res["logsBloom"] = toJS( _t.bloom() );
    if ( _t.hasStatusCode() )
        res["status"] = toString0x< uint8_t >( _t.statusCode() );
    else
        res["stateRoot"] = toJS( _t.stateRoot() );

    std::string strRevertReason = _t.getRevertReason();
    if ( !strRevertReason.empty() )
        res["revertReason"] = strRevertReason;

    res["type"] = toJS( _t.txType() );
    res["effectiveGasPrice"] = toJS( _t.effectiveGasPrice() );
    return res;
}

boost::json::object toBoostJson(
    dev::eth::LogEntry const& _e, boost::json::storage_ptr const& _storage ) {
    boost::json::object res( _storage );
    res["data"] = toJS( _e.data );
    res["address"] = toJS( _e.address );
    boost::json::array& topics = res["topics"].emplace_array();
    topics.reserve( _e.topics.size() );
    for ( auto const& t : _e.topics )
        topics.emplace_back( toJS( t ) );
    return res;
}

boost::json::value toBoostJson(
    dev::eth::LocalisedLogEntry const& _e, boost::json::storage_ptr const& _storage ) {
    if ( _e.isSpecial )
        return boost::json::value( toJS( _e.special ), _storage );

    boost::json::object res =
        toBoostJson( static_cast< dev::eth::LogEntry const& >( _e ), _storage );
    res["polarity"] = _e.polarity == BlockPolarity::Live;
    if ( _e.mined ) {
        res["type"] = "mined";
        res["blockNumber"] = toJS( _e.blockNumber );
        res["blockHash"] = toJS( _e.blockHash );
        res["logIndex"] = toJS( _e.logIndex );
        res["transactionHash"] = toJS( _e.transactionHash );
        res["transactionIndex"] = toJS( _e.transactionIndex );
    } else {
        res["type"] = "pending";
        res["blockNumber"] = nullptr;
        res["blockHash"] = nullptr;
        res["logIndex"] = nullptr;
        res["transactionHash"] = nullptr;
        res["transactionIndex"] = nullptr;
    }
    return res;
}

boost::json::object toBoostJson( dev::eth::LocalisedTransactionReceipt const& _t,
    boost::json::storage_ptr const& _storage ) {
    boost::json::object res( _storage );

    res["from"] = toJS( _t.from() );
    res["to"] = toJS( _t.to() );

    res["transactionHash"] = toJS( _t.hash() );
    res["transactionIndex"] = toJS( _t.transactionIndex() );
    res["blockHash"] = toJS( _t.blockHash() );
    res["blockNumber"] = toJS( _t.blockNumber() );
    res["cumulativeGasUsed"] = toJS( _t.cumulativeGasUsed() );
    res["gasUsed"] = toJS( _t.gasUsed() );

    // The "contractAddress" field must be null for all types of trasactions but contract deployment
    // ones. The contract deployment transaction is special because it's the only type of
    // transaction with "to" filed set to null.
    dev::Address contractAddress = _t.contractAddress();
    if ( contractAddress == dev::Address( 0 ) )
        res["contractAddress"] = nullptr;
    else
        res["contractAddress"] = toJS( contractAddress );

    res["logs"] = dev::toBoostJson( _t.localisedLogs(), _storage );
    res["logsBloom"] = toJS( _t.bloom() );
    if ( _t.hasStatusCode() )
        res["status"] = toString0x< uint8_t >( _t.statusCode() );
    else
        res["stateRoot"] = toJS( _t.stateRoot() );

    std::string strRevertReason = _t.getRevertReason();
    if ( !strRevertReason.empty() )
        res["revertReason"] = strRevertReason;

    res["type"] = toJS( _t.txType() );
    res["effectiveGasPrice"] = toJS( _t.effectiveGasPrice() );
    return res;
}

Json::Value toJson( dev::eth::Transaction const& _t ) {
    Json::Value res;
    if ( _t ) {
        res["to"] = _t.isCreation() ? Json::Value() : toJS( _t.to() );
        res["from"] = toJS( _t.from() );
        res["gas"] = toJS( _t.gas() );
        res["gasPrice"] = toJS( _t.gasPrice() );
        res["value"] = toJS( _t.value() );
        res["data"] = toJS( _t.data(), 32 );
        res["nonce"] = toJS( _t.nonce() );
        res["r"] = toJS( _t.signature().r );
        res["s"] = toJS( _t.signature().s );
        if ( _t.txType() == dev::eth::TransactionType::Legacy ) {
            if ( _t.isReplayProtected() )
                res["v"] = toJS( 2 * _t.chainId() + 35 + _t.signature().v );
            else
                res["v"] = toJS( 27 + _t.signature().v );
        } else
            res["v"] = toJS( _t.signature().v );
        res["type"] = toJS( int( _t.txType() ) );
        if ( _t.txType() != dev::eth::TransactionType::Legacy ) {
            res["chainId"] = toJS( _t.chainId() );
            res["yParity"] = toJS( _t.signature().v );
            res["accessList"] = Json::Value( Json::arrayValue );
            for ( const auto& d : _t.accessList() ) {
                auto list = RLP( d );
                Json::Value accessList;
                accessList["address"] = dev::toHexPrefixed( list[0].toBytes() );
                accessList["storageKeys"] = Json::Value( Json::arrayValue );
                for ( const auto& k : list[1].toList() ) {
                    accessList["storageKeys"].append( dev::toHexPrefixed( k.toBytes() ) );
                }
                res["accessList"].append( accessList );
            }
            if ( _t.txType() == dev::eth::TransactionType::Type2 ) {
                res["maxPriorityFeePerGas"] = toJS( _t.maxPriorityFeePerGas() );
                res["maxFeePerGas"] = toJS( _t.maxFeePerGas() );
            }
        }
    }

    res["hash"] = toJS( _t.sha3( WithSignature ) );
    res["sighash"] = toJS( _t.sha3( WithoutSignature ) );

    return res;
}

Json::Value toJson( dev::eth::Transaction const& _t, bytes const& _rlp ) {
    Json::Value res;
    res["raw"] = toJS( _rlp );
    res["tx"] = toJson( _t );
    return res;
}

Json::Value toJson( dev::eth::LocalisedTransaction const& _t ) {
    Json::Value res;
    if ( _t ) {
        res["blockHash"] = toJS( _t.blockHash() );
        res["blockNumber"] = toJS( _t.blockNumber() );
        res["from"] = toJS( _t.safeSender() );
        res["gas"] = toJS( _t.gas() );
        res["gasPrice"] = toJS( _t.gasPrice() );
        res["hash"] = toJS( _t.sha3() );
        res["input"] = toJS( _t.data() );
        res["nonce"] = toJS( _t.nonce() );
        res["to"] = _t.isCreation() ? Json::Value() : toJS( _t.receiveAddress() );
        res["transactionIndex"] = toJS( _t.transactionIndex() );
        res["value"] = toJS( _t.value() );
        if ( _t.txType() == dev::eth::TransactionType::Legacy ) {
            if ( _t.isReplayProtected() )
                res["v"] = toJS( 2 * _t.chainId() + 35 + _t.signature().v );
            else
                res["v"] = toJS( 27 + _t.signature().v );
        } else
            res["v"] = toJS( _t.signature().v );
        res["r"] = toJS( _t.signature().r.hex() );
        res["s"] = toJS( _t.signature().s.hex() );
        res["type"] = toJS( int( _t.txType() ) );
        if ( _t.txType() != dev::eth::TransactionType::Legacy ) {
            res["chainId"] = toJS( _t.chainId() );
            res["yParity"] = toJS( _t.signature().v );
            res["accessList"] = Json::Value( Json::arrayValue );
            for ( const auto& d : _t.accessList() ) {
                auto list = RLP( d );
                Json::Value accessList;
                accessList["address"] = dev::toHexPrefixed( list[0].toBytes() );
                accessList["storageKeys"] = Json::Value( Json::arrayValue );
                for ( const auto& k : list[1].toList() ) {
                    accessList["storageKeys"].append( dev::toHexPrefixed( k.toBytes() ) );
                }
                res["accessList"].append( accessList );
            }
            if ( _t.txType() != dev::eth::TransactionType::Type1 ) {
                res["maxPriorityFeePerGas"] = toJS( _t.maxPriorityFeePerGas() );
                res["maxFeePerGas"] = toJS( _t.maxFeePerGas() );
            }
        }
    }
    return res;
}

Json::Value toJson( dev::eth::LocalisedLogEntry const& _e ) {
    Json::Value res;

    if ( _e.isSpecial )
        res = toJS( _e.special );
    else {
        res = toJson( static_cast< dev::eth::LogEntry const& >( _e ) );
        res["polarity"] = _e.polarity == BlockPolarity::Live ? true : false;
        if ( _e.mined ) {
            res["type"] = "mined";
            res["blockNumber"] = toJS( _e.blockNumber );
            res["blockHash"] = toJS( _e.blockHash );
            res["logIndex"] = toJS( _e.logIndex );
            res["transactionHash"] = toJS( _e.transactionHash );
            res["transactionIndex"] = toJS( _e.transactionIndex );
        } else {
            res["type"] = "pending";
            res["blockNumber"] = Json::Value( Json::nullValue );
            res["blockHash"] = Json::Value( Json::nullValue );
            res["logIndex"] = Json::Value( Json::nullValue );
            res["transactionHash"] = Json::Value( Json::nullValue );
            res["transactionIndex"] = Json::Value( Json::nullValue );
        }
    }
    return res;
}

Json::Value toJson( dev::eth::LogEntry const& _e ) {
    Json::Value res;
    res["data"] = toJS( _e.data );
    res["address"] = toJS( _e.address );
    res["topics"] = Json::Value( Json::arrayValue );
    for ( auto const& t : _e.topics )
        res["topics"].append( toJS( t ) );
    return res;
}

Json::Value toJson(
    std::unordered_map< h256, dev::eth::LocalisedLogEntries > const& _entriesByBlock,
    vector< h256 > const& _order ) {
    Json::Value res( Json::arrayValue );
    for ( auto const& i : _order ) {
        auto entries = _entriesByBlock.at( i );
        Json::Value currentBlock( Json::objectValue );
        LocalisedLogEntry entry = entries[0];
        if ( entry.mined ) {
            currentBlock["blockNumber"] = toJS( entry.blockNumber );
            currentBlock["blockHash"] = toJS( entry.blockHash );
            currentBlock["type"] = "mined";
        } else
            currentBlock["type"] = "pending";

        currentBlock["polarity"] = entry.polarity == BlockPolarity::Live ? true : false;
        currentBlock["logs"] = Json::Value( Json::arrayValue );

        for ( LocalisedLogEntry const& e : entries ) {
            Json::Value log( Json::objectValue );
            log["logIndex"] = e.logIndex;
            log["transactionIndex"] = e.transactionIndex;
            log["transactionHash"] = toJS( e.transactionHash );
            log["address"] = toJS( e.address );
            log["data"] = toJS( e.data );
            log["topics"] = Json::Value( Json::arrayValue );
            for ( auto const& t : e.topics )
                log["topics"].append( toJS( t ) );

            currentBlock["logs"].append( log );
        }

        res.append( currentBlock );
    }

    return res;
}

Json::Value toJsonByBlock( LocalisedLogEntries const& _entries ) {
    vector< h256 > order;
    unordered_map< h256, LocalisedLogEntries > entriesByBlock;

    for ( dev::eth::LocalisedLogEntry const& e : _entries ) {
        if ( e.isSpecial )  // skip special log
            continue;

        if ( entriesByBlock.count( e.blockHash ) == 0 ) {
            entriesByBlock[e.blockHash] = LocalisedLogEntries();
            order.push_back( e.blockHash );
        }

        entriesByBlock[e.blockHash].push_back( e );
    }

    return toJson( entriesByBlock, order );
}

TransactionSkeleton toTransactionSkeleton( Json::Value const& _json ) {
    TransactionSkeleton ret;
    if ( !_json.isObject() || _json.empty() )
        return ret;

    if ( !_json["from"].empty() )
        ret.from = jsToAddress( _json["from"].asString() );
    if ( !_json["to"].empty() && _json["to"].asString() != "0x" && !_json["to"].asString().empty() )
        ret.to = jsToAddress( _json["to"].asString() );
    else
        ret.creation = true;

    if ( !_json["value"].empty() )
        ret.value = jsToU256( _json["value"].asString() );

    if ( !_json["gas"].empty() )
        ret.gas = jsToU256( _json["gas"].asString() );

    if ( !_json["gasPrice"].empty() )
        ret.gasPrice = jsToU256( _json["gasPrice"].asString() );
    else if ( !_json["maxFeePerGas"].empty() )
        ret.gasPrice = jsToU256( _json["maxFeePerGas"].asString() );

    if ( !_json["code"].empty() )
        ret.data = jsToBytes( _json["code"].asString(), OnFailed::Throw );

    if ( !_json["data"].empty() )
        ret.data = jsToBytes( _json["data"].asString(), OnFailed::Throw );

    if ( !_json["input"].empty() )
        ret.data = jsToBytes( _json["input"].asString(), OnFailed::Throw );

    if ( !_json["nonce"].empty() )
        ret.nonce = jsToU256( _json["nonce"].asString() );
    return ret;
}

namespace {

// ends at the first NUL character, if there is one
std::string toString( boost::json::string const& _s ) {
    return _s.c_str();
}

std::optional< std::string > stringMember(
    boost::json::object const& _json, std::string_view _name ) {
    boost::json::value const* member = _json.if_contains( _name );
    if ( !member )
        return std::nullopt;
    if ( !member->is_string() )
        throw jsonrpc::JsonRpcException( jsonrpc::Errors::ERROR_RPC_INVALID_PARAMS );
    return toString( member->get_string() );
}

// a JSON number is honoured only within the range of int
std::optional< BlockNumber > filterBlockNumber( boost::json::value const& _json ) {
    if ( boost::json::string const* name = _json.if_string() )
        return jsToBlockNumber( toString( *name ) );
    if ( std::int64_t const* number = _json.if_int64(); number && std::in_range< int >( *number ) )
        return static_cast< BlockNumber >( *number );
    return std::nullopt;
}

void addFilterAddress( LogFilter& _filter, boost::json::value const& _address ) {
    if ( boost::json::string const* address = _address.if_string() )
        _filter.address( jsToAddress( toString( *address ) ) );
}

void addFilterTopic( LogFilter& _filter, unsigned _index, boost::json::value const& _topic ) {
    if ( boost::json::string const* topic = _topic.if_string() )
        _filter.topic( _index, jsToFixed< 32 >( toString( *topic ) ) );
}

}  // namespace

TransactionSkeleton boostJsonToTransactionSkeleton( boost::json::value const& _json ) {
    TransactionSkeleton ret;
    boost::json::object const* json = _json.if_object();
    if ( !json )
        return ret;

    if ( auto from = stringMember( *json, "from" ) )
        ret.from = jsToAddress( *from );

    auto to = stringMember( *json, "to" );
    if ( to && !to->empty() && *to != "0x" )
        ret.to = jsToAddress( *to );
    else
        ret.creation = true;

    if ( auto value = stringMember( *json, "value" ) )
        ret.value = jsToU256( *value );

    if ( auto gas = stringMember( *json, "gas" ) )
        ret.gas = jsToU256( *gas );

    if ( auto gasPrice = stringMember( *json, "gasPrice" ) )
        ret.gasPrice = jsToU256( *gasPrice );
    else if ( auto maxFeePerGas = stringMember( *json, "maxFeePerGas" ) )
        ret.gasPrice = jsToU256( *maxFeePerGas );

    for ( std::string_view name : { "code", "data", "input" } )
        if ( auto data = stringMember( *json, name ) )
            ret.data = jsToBytes( *data, OnFailed::Throw );

    if ( auto nonce = stringMember( *json, "nonce" ) )
        ret.nonce = jsToU256( *nonce );

    return ret;
}

LogFilter boostJsonToLogFilter( boost::json::value const& _json ) {
    LogFilter filter;
    boost::json::object const* json = _json.if_object();
    if ( !json )
        return filter;

    if ( boost::json::value const* fromBlock = json->if_contains( "fromBlock" ) )
        if ( std::optional< BlockNumber > number = filterBlockNumber( *fromBlock ) )
            filter.withEarliest( *number );
    if ( boost::json::value const* toBlock = json->if_contains( "toBlock" ) )
        if ( std::optional< BlockNumber > number = filterBlockNumber( *toBlock ) )
            filter.withLatest( *number );
    if ( boost::json::value const* address = json->if_contains( "address" ) ) {
        if ( boost::json::array const* addresses = address->if_array() )
            for ( boost::json::value const& addr : *addresses )
                addFilterAddress( filter, addr );
        else
            addFilterAddress( filter, *address );
    }
    boost::json::value const* topics = json->if_contains( "topics" );
    if ( topics && topics->is_array() ) {
        unsigned topicIndex = 0;
        for ( boost::json::value const& topicValue : topics->get_array() ) {
            if ( boost::json::array const* alternatives = topicValue.if_array() )
                for ( boost::json::value const& t : *alternatives )
                    addFilterTopic( filter, topicIndex, t );
            else
                addFilterTopic( filter, topicIndex, topicValue );
            topicIndex++;
        }
    }
    return filter;
}

// TODO: this should be removed once we decide to remove backward compatibility with old log filters
dev::eth::LogFilter toLogFilter( Json::Value const& _json )  // commented to avoid warning.
                                                             // Uncomment once in use @ PoC-7.
{
    dev::eth::LogFilter filter;
    if ( !_json.isObject() || _json.empty() )
        return filter;

    // check only !empty. it should throw exceptions if input params are incorrect
    if ( !_json["fromBlock"].empty() )
        filter.withEarliest( dev::eth::jsToBlockNumber( _json["fromBlock"].asString() ) );
    if ( !_json["toBlock"].empty() )
        filter.withLatest( dev::eth::jsToBlockNumber( _json["toBlock"].asString() ) );
    if ( !_json["address"].empty() ) {
        if ( _json["address"].isArray() )
            for ( auto i : _json["address"] )
                filter.address( jsToAddress( i.asString() ) );
        else
            filter.address( jsToAddress( _json["address"].asString() ) );
    }
    if ( !_json["topics"].empty() )
        for ( unsigned i = 0; i < _json["topics"].size(); i++ ) {
            if ( _json["topics"][i].isArray() ) {
                for ( auto t : _json["topics"][i] )
                    if ( !t.isNull() )
                        filter.topic( i, jsToFixed< 32 >( t.asString() ) );
            } else if ( !_json["topics"][i].isNull() )  // if it is anything else then string, it
                                                        // should and will fail
                filter.topic( i, jsToFixed< 32 >( _json["topics"][i].asString() ) );
        }
    return filter;
}

bool validateEIP1898Json( boost::json::value const& _json ) {
    boost::json::object const* json = _json.if_object();
    if ( !json )
        return false;

    if ( boost::json::value const* blockHash = json->if_contains( "blockHash" ) ) {
        if ( !blockHash->is_string() || json->size() > 2 )
            return false;
        if ( json->size() == 1 )
            return true;
        boost::json::value const* requireCanonical = json->if_contains( "requireCanonical" );
        return requireCanonical && requireCanonical->is_bool();
    }
    boost::json::value const* blockNumber = json->if_contains( "blockNumber" );
    return blockNumber && blockNumber->is_string() && json->size() == 1;
}

std::string getBlockFromEIP1898Json( boost::json::value const& _json ) {
    if ( boost::json::string const* block = _json.if_string() )
        return block->c_str();

    if ( !dev::eth::validateEIP1898Json( _json ) )
        throw jsonrpc::JsonRpcException( jsonrpc::Errors::ERROR_RPC_INVALID_PARAMS );

    return "latest";
}

}  // namespace eth

// ////////////////////////////////////////////////////////////////////////////////////
// rpc
// ////////////////////////////////////////////////////////////////////////////////////

namespace rpc {
h256 h256fromHex( string const& _s ) {
    try {
        return h256( _s );
    } catch ( boost::exception const& ) {
        throw jsonrpc::JsonRpcException( "Invalid hex-encoded string: " + _s );
    }
}
}  // namespace rpc

}  // namespace dev
