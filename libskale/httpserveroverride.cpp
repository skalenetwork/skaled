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
 * @file httpserveroverride.cpp
 * @author Dima Litvinov
 * @date 2018
 */

#include "httpserveroverride.h"

#include <libdevcore/microprofile.h>

#include <libdevcore/Common.h>
#include <libdevcore/Log.h>

#include <jsonrpccpp/common/specificationparser.h>

#include <cassert>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <list>
#include <set>
#include <span>
#include <sstream>
#include <unordered_map>
#include <vector>

#include <arpa/inet.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

#include <libdevcore/CommonData.h>
#include <libethashseal/EthashClient.h>
#include <libethcore/CommonJS.h>
#include <libethcore/Exceptions.h>
#include <libethereum/Client.h>
#include <libweb3jsonrpc/JsonHelper.h>
#include <sys/types.h>

#if ( defined MSIZE )
#undef MSIZE
#endif

#include "libweb3jsonrpc/SkaleStats.h"


#include <libethereum/Block.h>
#include <libethereum/Transaction.h>
#include <libweb3jsonrpc/Eth.h>
#include <libweb3jsonrpc/Skale.h>

#include <skutils/eth_utils.h>
#include <skutils/json_limits.h>
#include <skutils/json_rpc.h>
#include <skutils/multithreading.h>
#include <skutils/network.h>
#include <skutils/task_performance.h>
#include <skutils/url.h>

#include <boost/algorithm/string/predicate.hpp>

#include <iostream>


#if INT_MAX == 32767
// 16 bits
#define SKALED_WS_SUBSCRIPTION_TYPE_MASK 0xF000
#define SKALED_WS_SUBSCRIPTION_TYPE_NEW_PENDING_TRANSACTION 0x1000
#define SKALED_WS_SUBSCRIPTION_TYPE_NEW_BLOCK 0x2000
#define SKALED_WS_SUBSCRIPTION_TYPE_SKALE_STATS 0x3000
#elif INT_MAX == 2147483647
// 32 bits
#define SKALED_WS_SUBSCRIPTION_TYPE_MASK 0xF0000000
#define SKALED_WS_SUBSCRIPTION_TYPE_NEW_PENDING_TRANSACTION 0x10000000
#define SKALED_WS_SUBSCRIPTION_TYPE_NEW_BLOCK 0x20000000
#define SKALED_WS_SUBSCRIPTION_TYPE_SKALE_STATS 0x30000000
#elif INT_MAX == 9223372036854775807
// 64 bits
#define SKALED_WS_SUBSCRIPTION_TYPE_MASK 0xF000000000000000
#define SKALED_WS_SUBSCRIPTION_TYPE_NEW_PENDING_TRANSACTION 0x1000000000000000
#define SKALED_WS_SUBSCRIPTION_TYPE_NEW_BLOCK 0x2000000000000000
#define SKALED_WS_SUBSCRIPTION_TYPE_SKALE_STATS 0x3000000000000000
#else
#error "What kind of weird system are you on? We cannot detect size of int"
#endif

namespace fs = boost::filesystem;

using nlohmann::json;
using skutils::unddos::e_high_load_detection_result_t;

namespace {

const boost::json::value c_unknownId( "-1" );

/// The calls of a request: the elements of a batch, or the request itself
std::span< const boost::json::value > callsOf( const boost::json::value& _request ) {
    if ( const boost::json::array* batch = _request.if_array() )
        return { batch->data(), batch->size() };
    return { &_request, 1 };
}

/// method and id are those of the last call checked, unddos and error answers use them
struct checked_calls_t {
    bool isValid = false;
    string method;
    const boost::json::value* id = &c_unknownId;
};

/// Every call needs a "method" name and an "id", a batch must not exceed _maxCountInBatch
checked_calls_t checkCalls( const boost::json::value& _request, size_t _maxCountInBatch ) {
    checked_calls_t checked;
    for ( const boost::json::value& call : callsOf( _request ) ) {
        const std::string_view method = skutils::json_rpc::method_of( call );
        if ( method.empty() )
            return checked;
        checked.method = method;
        const boost::json::value* id = skutils::json_rpc::id_of( call );
        if ( !id )
            return checked;
        checked.id = id;
    }
    checked.isValid = !_request.is_array() || _request.get_array().size() <= _maxCountInBatch;
    return checked;
}

/// _batch starts as "[" and is closed with "]" after the last answer
void appendToBatch( string& _batch, const string& _answer ) {
    if ( _batch.size() > 1 )
        _batch += ',';
    _batch += _answer;
}

void shortenString( boost::json::value& _jo, size_t _maxLength ) {
    boost::json::string* str = _jo.if_string();
    if ( str && str->size() > _maxLength ) {
        str->resize( _maxLength );
        str->append( "..." );
    }
}

}  // namespace

namespace skale {
namespace server {
namespace helper {

dev::eth::LogFilter toLogFilter( const nlohmann::json& jo ) {
    dev::eth::LogFilter filter;
    if ( ( !jo.is_object() ) || jo.size() == 0 )
        return filter;

    // check only !empty. it should throw exceptions if input params are incorrect
    if ( jo.count( "fromBlock" ) > 0 )
        filter.withEarliest( dev::eth::jsToBlockNumber( jo["fromBlock"].get< std::string >() ) );
    if ( jo.count( "toBlock" ) > 0 )
        filter.withLatest( dev::eth::jsToBlockNumber( jo["toBlock"].get< std::string >() ) );
    if ( jo.count( "address" ) > 0 ) {
        if ( jo["address"].is_array() )
            for ( auto i : jo["address"] )
                filter.address( dev::jsToAddress( i.get< std::string >() ) );
        else
            filter.address( dev::jsToAddress( jo["address"].get< std::string >() ) );
    }
    if ( jo.count( "topics" ) > 0 )
        for ( unsigned i = 0; i < jo["topics"].size(); i++ ) {
            if ( jo["topics"][i].is_array() ) {
                for ( auto t : jo["topics"][i] )
                    if ( !t.is_null() )
                        filter.topic( i, dev::jsToFixed< 32 >( t.get< std::string >() ) );
            } else if ( !jo["topics"][i].is_null() )  // if it is anything else then string, it
                                                      // should and will fail
                filter.topic( i, dev::jsToFixed< 32 >( jo["topics"][i].get< std::string >() ) );
        }
    return filter;
}

nlohmann::json nljsBlockNumber( dev::eth::BlockNumber uBlockNumber ) {
    if ( uBlockNumber == dev::eth::LatestBlock )
        return nlohmann::json( "latest" );
    if ( uBlockNumber == 0 )
        return nlohmann::json( "earliest" );
    if ( uBlockNumber == dev::eth::PendingBlock )
        return nlohmann::json( "pending" );
    return dev::toJS( uBlockNumber );
}

nlohmann::json toJson( std::unordered_map< dev::h256, dev::eth::LocalisedLogEntries > const& eb,
    std::vector< dev::h256 > const& order ) {
    nlohmann::json res = nlohmann::json::array();
    for ( auto const& i : order ) {
        auto entries = eb.at( i );
        nlohmann::json currentBlock = nlohmann::json::object();
        dev::eth::LocalisedLogEntry entry = entries[0];
        if ( entry.mined ) {
            currentBlock["blockNumber"] = nljsBlockNumber( entry.blockNumber );
            currentBlock["blockHash"] = toJS( entry.blockHash );
            currentBlock["type"] = "mined";
        } else
            currentBlock["type"] = "pending";
        currentBlock["polarity"] = entry.polarity == dev::eth::BlockPolarity::Live ? true : false;
        currentBlock["logs"] = nlohmann::json::array();
        for ( dev::eth::LocalisedLogEntry const& e : entries ) {
            nlohmann::json log = nlohmann::json::object();
            log["logIndex"] = e.logIndex;
            log["transactionIndex"] = e.transactionIndex;
            log["transactionHash"] = toJS( e.transactionHash );
            log["address"] = dev::toJS( e.address );
            log["data"] = dev::toJS( e.data );
            log["topics"] = nlohmann::json::array();
            for ( auto const& t : e.topics )
                log["topics"].push_back( dev::toJS( t ) );
            currentBlock["logs"].push_back( log );
        }
        res.push_back( currentBlock );
    }
    return res;
}

nlohmann::json toJsonByBlock( dev::eth::LocalisedLogEntries const& le ) {
    std::vector< dev::h256 > order;
    std::unordered_map< dev::h256, dev::eth::LocalisedLogEntries > entriesByBlock;
    for ( dev::eth::LocalisedLogEntry const& e : le ) {
        if ( e.isSpecial )  // skip special log
            continue;
        if ( entriesByBlock.count( e.blockHash ) == 0 ) {
            entriesByBlock[e.blockHash] = dev::eth::LocalisedLogEntries();
            order.push_back( e.blockHash );
        }
        entriesByBlock[e.blockHash].push_back( e );
    }
    return toJson( entriesByBlock, order );
}

bool checkParamsPresent(
    const char* strMethodName, const nlohmann::json& joRequest, nlohmann::json& joResponse ) {
    if ( joRequest.count( "params" ) > 0 )
        return true;
    nlohmann::json joError = nlohmann::json::object();
    joError["code"] = -32602;
    joError["message"] = std::string( "error in \"" ) + strMethodName +
                         "\" rpc method, json entry \"params\" is missing";
    joResponse["error"] = joError;
    return false;
}

bool checkParamsIsArray(
    const char* strMethodName, const nlohmann::json& joRequest, nlohmann::json& joResponse ) {
    if ( !checkParamsPresent( strMethodName, joRequest, joResponse ) )
        return false;
    const nlohmann::json& jarrParams = joRequest["params"];
    if ( jarrParams.is_array() )
        return true;
    nlohmann::json joError = nlohmann::json::object();
    joError["code"] = -32602;
    joError["message"] = std::string( "error in \"" ) + strMethodName +
                         "\" rpc method, json entry \"params\" must be array";
    joResponse["error"] = joError;
    return false;
}


};  // namespace helper
};  // namespace server
};  // namespace skale


namespace stats {


static nlohmann::json generate_subsystem_stats( string _subSystem ) {
    nlohmann::json jo = nlohmann::json::object();

    // note that no lock is needed here since the map is read only after being populated at init
    // and we use atomic ints


    for ( auto&& iterator : dev::rpc::SkaleStats::statsCounters ) {
        auto strSubsystemAndMethodName = iterator.first;
        if ( boost::algorithm::starts_with( strSubsystemAndMethodName, _subSystem ) ) {
            nlohmann::json joMethod = nlohmann::json::object();
            auto methodName = strSubsystemAndMethodName.substr( _subSystem.size() );
            LDB_CHECK( methodName.find( ':' ) == string::npos );
            dev::rpc::StatsCounter& statsCounter = iterator.second;
            joMethod["calls"] = ( uint64_t ) statsCounter.calls;
            joMethod["answers"] = ( uint64_t ) statsCounter.answers;
            joMethod["errors"] = ( uint64_t ) statsCounter.errors;

            if ( statsCounter.answers != 0 ) {
                auto answersToProcess = std::min(
                    ( uint64_t ) statsCounter.answers, statsCounter.answerTimeHistory.size() );

                uint64_t minAnswerTime = statsCounter.answerTimeHistory.front();
                uint64_t maxAnswerTime = minAnswerTime;
                uint64_t totalAnswerTime = minAnswerTime;


                for ( uint64_t i = 1; i < answersToProcess; i++ ) {
                    uint64_t answerTime = statsCounter.answerTimeHistory.at( i );
                    totalAnswerTime += answerTime;
                    minAnswerTime = std::min( minAnswerTime, answerTime );
                    maxAnswerTime = std::max( maxAnswerTime, answerTime );
                }

                joMethod["calls"] = ( uint64_t ) statsCounter.calls;
                joMethod["answers"] = ( uint64_t ) statsCounter.answers;
                joMethod["errors"] = ( uint64_t ) statsCounter.errors;
                joMethod["maxAnswerTime"] = ( ( double ) maxAnswerTime ) / 1000000.0;
                joMethod["minAnswerTime"] = ( ( double ) minAnswerTime ) / 1000000.0;
                joMethod["avgAnswerTime"] =
                    ( ( double ) totalAnswerTime ) / ( 1000000.0 * answersToProcess );
            }


            jo[methodName] = joMethod;
        }
    }
    return jo;
}


};  // namespace stats


const char* esm2str( e_server_mode_t esm ) {
    switch ( esm ) {
    case e_server_mode_t::esm_informational:
        return "std";
    case e_server_mode_t::esm_standard:
    default:
        return "nfo";
    }
}


SkaleStatsSubscriptionManager::SkaleStatsSubscriptionManager() : next_subscription_( 1 ) {}
SkaleStatsSubscriptionManager::~SkaleStatsSubscriptionManager() {
    unsubscribeAll();
}

SkaleStatsSubscriptionManager::subscription_id_t
SkaleStatsSubscriptionManager::nextSubscriptionID() {
    lock_type lock( mtx_ );
    subscription_id_t idSubscription = next_subscription_;
    ++next_subscription_;
    return idSubscription;
}

bool SkaleStatsSubscriptionManager::subscribe(
    SkaleStatsSubscriptionManager::subscription_id_t& idSubscription, SkaleWsPeer* pPeer,
    size_t nIntervalMilliseconds ) {
    idSubscription = 0;
    if ( !pPeer )
        return false;
    if ( !pPeer->isConnected() )
        return false;
    static const size_t g_nIntervalMillisecondsMin = 500;
    if ( nIntervalMilliseconds < g_nIntervalMillisecondsMin )
        nIntervalMilliseconds = g_nIntervalMillisecondsMin;
    lock_type lock( mtx_ );
    idSubscription = nextSubscriptionID();
    subscription_data_t subscriptionData;
    subscriptionData.m_idSubscription = idSubscription;
    subscriptionData.m_pPeer = pPeer;
    subscriptionData.m_nIntervalMilliseconds = nIntervalMilliseconds;
    skutils::dispatch::repeat(
        subscriptionData.m_pPeer->m_strPeerQueueID,
        [this, subscriptionData, idSubscription]() -> void {
            if ( subscriptionData.m_pPeer && subscriptionData.m_pPeer->isConnected() ) {
                nlohmann::json joParams = nlohmann::json::object();
                joParams["subscription"] = dev::toJS(
                    subscriptionData.m_idSubscription | SKALED_WS_SUBSCRIPTION_TYPE_SKALE_STATS );
                joParams["stats"] = getSSO().provideSkaleStats();
                nlohmann::json joNotification = nlohmann::json::object();
                joNotification["jsonrpc"] = "2.0";
                joNotification["method"] = "eth_subscription";
                joNotification["params"] = joParams;
                std::string strNotification = joNotification.dump();
                if ( getSSO().opts_.isTraceCalls_ )
                    BOOST_LOG( m_loggerDebug )
                        << " <<< " << subscriptionData.m_pPeer->getRelay().nfoGetSchemeUC() << " "
                        << " <<< " << subscriptionData.m_pPeer->getRelay().nfoGetSchemeUC()
                        << "/TX <<< " << subscriptionData.m_pPeer->desc() << " <<< "
                        << subscriptionData.m_pPeer->implPreformatTrafficJsonMessage(
                               strNotification, false );
                skutils::dispatch::async( subscriptionData.m_pPeer->m_strPeerQueueID,
                    [subscriptionData, strNotification, idSubscription, this]() -> void {
                        bool bMessageSentOK = false;
                        try {
                            bMessageSentOK = subscriptionData.m_pPeer.get_unconst()->sendMessage(
                                skutils::tools::trim_copy( strNotification ) );
                            if ( !bMessageSentOK )
                                throw std::runtime_error(
                                    "eth_subscription/skaleStats failed to sent message" );
                        } catch ( std::exception& ex ) {
                            BOOST_LOG( m_loggerError )
                                << "eth_subscription/skaleStats"
                                << " will uninstall watcher callback because of "
                                << "exception: " << ex.what();
                        } catch ( ... ) {
                            BOOST_LOG( m_loggerError )
                                << "eth_subscription/skaleStats"
                                << " will uninstall watcher callback because of "
                                << "unknown exception";
                        }
                        if ( !bMessageSentOK ) {
                            unsubscribe( idSubscription );
                        }
                    } );
                return;
            }
            if ( !subscriptionData.m_idDispatchJob.empty() )
                skutils::dispatch::stop( subscriptionData.m_idDispatchJob );
        },
        skutils::dispatch::duration_from_milliseconds( nIntervalMilliseconds ),
        &subscriptionData.m_idDispatchJob );
    map_subscriptions_[idSubscription] = subscriptionData;
    return true;
}

bool SkaleStatsSubscriptionManager::unsubscribe(
    const SkaleStatsSubscriptionManager::subscription_id_t& idSubscription ) {
    try {
        lock_type lock( mtx_ );
        map_subscriptions_t::iterator itFind = map_subscriptions_.find( idSubscription ),
                                      itEnd = map_subscriptions_.end();
        if ( itFind == itEnd )
            return false;
        subscription_data_t subscriptionData = itFind->second;
        map_subscriptions_.erase( itFind );
        if ( !subscriptionData.m_idDispatchJob.empty() )
            skutils::dispatch::stop( subscriptionData.m_idDispatchJob );
        return true;
    } catch ( ... ) {
        return false;
    }
}

void SkaleStatsSubscriptionManager::unsubscribeAll() {
    lock_type lock( mtx_ );
    std::list< subscription_id_t > lst;
    map_subscriptions_t::iterator itWalk = map_subscriptions_.begin();
    map_subscriptions_t::iterator itEnd = map_subscriptions_.end();
    for ( ; itWalk != itEnd; ++itWalk ) {
        subscription_id_t idSubscription = itWalk->first;
        lst.push_back( idSubscription );
    }
    for ( const subscription_id_t& idSubscription : lst ) {
        unsubscribe( idSubscription );
    }
}


SkaleServerConnectionsTrackHelper::SkaleServerConnectionsTrackHelper( SkaleServerOverride& sso )
    : m_sso( sso ) {
    m_sso.connection_counter_inc();
}

SkaleServerConnectionsTrackHelper::~SkaleServerConnectionsTrackHelper() {
    m_sso.connection_counter_dec();
}


SkaleWsPeer::SkaleWsPeer( skutils::ws::server& srv, const skutils::ws::hdl_t& hdl )
    : skutils::ws::peer( srv, hdl ),
      m_strPeerQueueID( skutils::dispatch::generate_id( this, "relay_peer" ) ) {}
SkaleWsPeer::~SkaleWsPeer() {
    uninstallAllWatches();
    skutils::dispatch::remove( m_strPeerQueueID );
}

void SkaleWsPeer::register_ws_conn_for_origin() {
    if ( m_strUnDdosOrigin.empty() ) {
        SkaleServerOverride* pSO = pso();
        skutils::url url_unddos_origin( getRemoteIp() );
        try {
            m_strUnDdosOrigin = url_unddos_origin.host();
        } catch ( ... ) {
        }
        if ( m_strUnDdosOrigin.empty() )
            m_strUnDdosOrigin = "N/A";
    }
}

std::string SkaleWsPeer::getLoggerName() const {
    return getRelay().nfoGetSchemeUC() + "/" + std::to_string( getRelay().serverIndex() );
}

void SkaleWsPeer::onPeerRegister() {
    SkaleServerOverride* pSO = pso();
    if ( pSO->opts_.isTraceCalls_ )
        BOOST_LOG( m_loggerDebug ) << getLoggerName() << ": "
                                   << "peer registered";

    skutils::ws::peer::onPeerRegister();
    register_ws_conn_for_origin();
}
void SkaleWsPeer::onPeerUnregister() {  // peer will no longer receive onMessage after call to
                                        // this
    m_pSSCTH.reset();
    SkaleServerOverride* pSO = pso();
    if ( pSO->opts_.isTraceCalls_ )
        BOOST_LOG( m_loggerDebug ) << getLoggerName() << ": "
                                   << "peer unregistered";
    skutils::ws::peer::onPeerUnregister();
    uninstallAllWatches();
    string strQueueIdToRemove = m_strPeerQueueID;
    skutils::dispatch::async( "ws-queue-remover", [strQueueIdToRemove]() -> void {
        skutils::dispatch::remove( strQueueIdToRemove );  // remove queue earlier
    } );
}

void SkaleWsPeer::onMessage( const std::string& msg, skutils::ws::opcv eOpCode ) {
    SkaleServerOverride* pSO = pso();
    if ( pSO->isShutdownMode() ) {
        BOOST_LOG( m_loggerWarning ) << " >>> " << getLoggerName() << ": "
                                     << "/RX >>> " << desc() << " >>> "
                                     << "";

        skutils::dispatch::remove( m_strPeerQueueID );  // remove queue earlier
        return;
    }
    if ( eOpCode != skutils::ws::opcv::text ) {
        // throw std::runtime_error( "only ws text messages are supported" );
        BOOST_LOG( m_loggerWarning )
            << " >>> " << getLoggerName() << ": "
            << "/RX >>> " << desc() << " >>> "
            << " got binary message and will try to interpret it as text: " << msg;
    }
    skutils::retain_release_ptr< SkaleWsPeer > pThis = this;
    auto fnAnswerBadRequest = [this, &pThis]( const boost::json::value& joID, int nCode,
                                  const std::string& e ) {
        BOOST_LOG( m_loggerError ) << pThis->getRelay().nfoGetSchemeUC() + "/" +
                                          std::to_string( pThis->getRelay().serverIndex() ) +
                                          "/ERR " + pThis->desc() + " " + e;
        pThis.get_unconst()->sendMessage( skutils::json_rpc::error_answer( joID, nCode, e ) );
    };
    // the calls are served later from the queue of this peer, the storage lives as long as they do
    boost::system::error_code ec;
    const auto pRequest = std::make_shared< const boost::json::value >( skutils::json_rpc::parse(
        msg, ec, boost::json::make_shared_resource< boost::json::monotonic_resource >() ) );
    if ( ec == boost::json::error::too_deep ) {
        fnAnswerBadRequest( nullptr, -32600,
            "Bad JSON RPC request: JSON is nested deeper than " +
                std::to_string( skutils::json_limits::MAX_NESTING_DEPTH ) + " levels" );
        return;
    }
    const checked_calls_t checked =
        ec ? checked_calls_t() : checkCalls( *pRequest, pSO->maxCountInBatchJsonRpcRequest_ );
    if ( !checked.isValid ) {
        fnAnswerBadRequest( *checked.id, -32000, "Bad JSON RPC request: " + msg );
        return;
    }
    //
    // unddos
    skutils::unddos::e_high_load_detection_result_t ehldr =
        pSO->unddos_.register_call_from_origin( m_strUnDdosOrigin, checked.method );
    switch ( ehldr ) {
    case skutils::unddos::e_high_load_detection_result_t::ehldr_detected_ban_per_sec:  // ban by too
                                                                                       // high load
                                                                                       // per minute
    case skutils::unddos::e_high_load_detection_result_t::ehldr_detected_ban_per_min:  // ban by too
                                                                                       // high load
                                                                                       // per second
    case skutils::unddos::e_high_load_detection_result_t::ehldr_already_banned:  // still banned
    case skutils::unddos::e_high_load_detection_result_t::ehldr_bad_origin:
        pThis.get_unconst()->sendMessage( skutils::json_rpc::error_answer(
            *checked.id, -32000, "Too many request for this method from this IP address" ) );
        return;
    case skutils::unddos::e_high_load_detection_result_t::ehldr_no_error:
    default: {
        // no error
    } break;
    }  // switch( ehldr )
    //
    // WS-processing-lambda
    auto fnAsyncMessageHandler = [this, pThis, pRequest, pSO]() -> void {  // WS-processing-lambda
        const bool isBatch = pRequest->is_array();
        std::string strBatchAnswer( "[" );
        std::unique_ptr< dev::Logger > logger;
        for ( const boost::json::value& call : callsOf( *pRequest ) ) {
            const boost::json::object& joRequest = call.get_object();
            const string strMethod( skutils::json_rpc::method_of( call ) );
            const boost::json::value& joID = *skutils::json_rpc::id_of( call );
            //
            std::string strPerformanceQueueName =
                skutils::tools::format( "rpc/%s/%zu/%s", pThis->getRelay().nfoGetSchemeUC().c_str(),
                    pThis->getRelay().serverIndex(), pThis->desc( false ).c_str() );
            std::string strPerformanceActionName =
                skutils::tools::format( "%s task %zu", pThis->getRelay().nfoGetSchemeUC().c_str(),
                    pThis.get_unconst()->nTaskNumberInPeer_++ );
            //
            auto beginTime = chrono::system_clock::now();
            if ( logger = pSO->getLoggerFromMethodTraceVerbosity( strMethod ) )
                BOOST_LOG( *logger )
                    << " >>> " + pThis->getRelay().nfoGetSchemeUC() + "/" +
                           std::to_string( pThis->getRelay().serverIndex() ) + "/RX >>> " +
                           pThis->desc() + " >>> " +
                           SkaleServerOverride::implPreformatTrafficJsonMessage( call, true );
            std::string strResponse;
            auto fnAnswerError = [&]( const char* e ) {
                BOOST_LOG( m_loggerError )
                    << pThis->getRelay().nfoGetSchemeUC() + "/" +
                           std::to_string( pThis->getRelay().serverIndex() ) + "/ERR " +
                           pThis->desc() + " " + e;
                strResponse = skutils::json_rpc::error_answer( joID, -32000, e );
            };
            try {
                if ( !pThis.get_unconst()->handleWebSocketSpecificRequest(
                         pThis->getRelay().esm_, strMethod, joRequest, strResponse ) ) {
                    jsonrpc::IClientConnectionHandler* handler = pSO->GetHandler( "/" );
                    if ( handler == nullptr )
                        throw std::runtime_error( "No client connection handler found" );
                    handler->HandleRequest( boost::json::serialize( call ), strResponse );
                }
                if ( strResponse.empty() )
                    throw std::runtime_error( "No answer from JSON RPC handler" );
            } catch ( const std::exception& ex ) {
                fnAnswerError( ex.what() );
            } catch ( ... ) {
                fnAnswerError( "unknown exception in SkaleServerOverride" );
            }
            if ( logger )
                BOOST_LOG( *logger )
                    << " <<< " + pThis->getRelay().nfoGetSchemeUC() + "/" +
                           std::to_string( pThis->getRelay().serverIndex() ) + "/TX <<< " +
                           pThis->desc() + " <<< " +
                           pThis->implPreformatTrafficJsonMessage( strResponse, false );
            if ( isBatch )
                appendToBatch( strBatchAnswer, strResponse );
            else
                pThis.get_unconst()->sendMessage( strResponse );
            uint64_t lfExecutionDuration =
                chrono::duration_cast< chrono::seconds >( chrono::system_clock::now() - beginTime )
                    .count();  // in seconds
            if ( lfExecutionDuration >= pSO->opts_.lfExecutionDurationMaxForPerformanceWarning_ )
                pSO->logPerformanceWarning( lfExecutionDuration, -1,
                    pThis->getRelay().nfoGetSchemeUC().c_str(), pThis->getRelay().serverIndex(),
                    pThis->getRelay().esm_, pThis->getOrigin().c_str(), strMethod.c_str(), joID );
        }
        if ( isBatch )
            pThis.get_unconst()->sendMessage( strBatchAnswer += ']' );
    };  // WS-processing-lambda
    skutils::dispatch::async( pThis->m_strPeerQueueID, fnAsyncMessageHandler );
}

void SkaleWsPeer::onClose(
    const std::string& reason, int local_close_code, const std::string& local_close_code_as_str ) {
    SkaleServerOverride* pSO = pso();
    if ( pSO->opts_.isTraceCalls_ )
        BOOST_LOG( m_loggerDebug )
            << getLoggerName() + ": " << desc()
            << " peer close event with code=" << local_close_code << ", reason=" << reason;
    skutils::ws::peer::onClose( reason, local_close_code, local_close_code_as_str );
    uninstallAllWatches();
}

void SkaleWsPeer::onFail() {
    SkaleServerOverride* pSO = pso();
    if ( pSO->opts_.isTraceCalls_ )
        BOOST_LOG( m_loggerError ) << getLoggerName() << ": " << desc() << " peer fail event";
    skutils::ws::peer::onFail();
    uninstallAllWatches();
}

void SkaleWsPeer::onLogMessage(
    skutils::ws::e_ws_log_message_type_t eWSLMT, const std::string& msg ) {
    SkaleServerOverride* pSO = pso();
    if ( pSO->opts_.isTraceCalls_ ) {
        dev::Logger logger = getLoggerFromWsMsgType( eWSLMT );
        BOOST_LOG( logger ) << getLoggerName() << ": " << desc() << " peer log: " << msg;
    }
    skutils::ws::peer::onLogMessage( eWSLMT, msg );
}

SkaleRelayWS& SkaleWsPeer::getRelay() {
    return static_cast< SkaleRelayWS& >( srv() );
}
SkaleServerOverride* SkaleWsPeer::pso() {
    SkaleServerOverride* pSO = getRelay().pso();
    return pSO;
}
dev::eth::Interface* SkaleWsPeer::ethereum() const {
    const SkaleServerOverride* pSO = pso();
    return pSO->ethereum();
}

void SkaleWsPeer::uninstallAllWatches() {
    set_watche_ids_t sw;
    //
    sw = setInstalledWatchesLogs_;
    setInstalledWatchesLogs_.clear();
    auto pEthereum = ethereum();
    for ( auto iw : sw ) {
        try {
            pEthereum->uninstallWatch( iw );
        } catch ( ... ) {
        }
    }
    //
    sw = setInstalledWatchesNewPendingTransactions_;
    setInstalledWatchesNewPendingTransactions_.clear();
    for ( auto iw : sw ) {
        try {
            pEthereum->uninstallNewPendingTransactionWatch( iw );
        } catch ( ... ) {
        }
    }
    //
    sw = setInstalledWatchesNewBlocks_;
    setInstalledWatchesNewBlocks_.clear();
    for ( auto iw : sw ) {
        try {
            pEthereum->uninstallNewBlockWatch( iw );
        } catch ( ... ) {
        }
    }
}


bool SkaleWsPeer::handleWebSocketSpecificRequest( e_server_mode_t esm, const string& strMethod,
    const boost::json::object& joRequest, std::string& strResponse ) {
    const ws_rpc_map_t::const_iterator itFind = g_ws_rpc_map.find( strMethod );
    if ( itFind == g_ws_rpc_map.end() )
        return pso()->handleProtocolSpecificRequest(
            getRemoteIp(), esm, strMethod, joRequest, nullptr, strResponse );

    // subscriptions work on nlohmann::json
    const nlohmann::json joRequestOfSubscription =
        nlohmann::json::parse( boost::json::serialize( joRequest ) );
    nlohmann::json joResponse = nlohmann::json::object();
    joResponse["jsonrpc"] = "2.0";
    joResponse["id"] = joRequestOfSubscription["id"];
    joResponse["result"] = nullptr;
    ( ( *this ).*( itFind->second ) )( esm, joRequestOfSubscription, joResponse );
    strResponse = joResponse.dump();
    return true;
}

const SkaleWsPeer::ws_rpc_map_t SkaleWsPeer::g_ws_rpc_map = {
    { "eth_subscribe", &SkaleWsPeer::eth_subscribe },
    { "eth_unsubscribe", &SkaleWsPeer::eth_unsubscribe },
};

void SkaleWsPeer::eth_subscribe(
    e_server_mode_t esm, const nlohmann::json& joRequest, nlohmann::json& joResponse ) {
    if ( !skale::server::helper::checkParamsIsArray( "eth_subscribe", joRequest, joResponse ) )
        return;
    const nlohmann::json& jarrParams = joRequest["params"];
    std::string strSubscriptionType;
    size_t idxParam, cntParams = jarrParams.size();
    for ( idxParam = 0; idxParam < cntParams; ++idxParam ) {
        const nlohmann::json& joParamItem = jarrParams[idxParam];
        if ( !joParamItem.is_string() )
            continue;
        strSubscriptionType = skutils::tools::trim_copy( joParamItem.get< std::string >() );
        break;
    }
    if ( strSubscriptionType == "logs" ) {
        eth_subscribe_logs( esm, joRequest, joResponse );
        return;
    }
    if ( strSubscriptionType == "newPendingTransactions" ||
         strSubscriptionType == "pendingTransactions" ) {
        eth_subscribe_newPendingTransactions( esm, joRequest, joResponse );
        return;
    }
    if ( strSubscriptionType == "newHeads" || strSubscriptionType == "newBlockHeaders" ) {
        eth_subscribe_newHeads( esm, joRequest, joResponse, false );
        return;
    }
    if ( strSubscriptionType == "skaleStats" ) {
        eth_subscribe_skaleStats( esm, joRequest, joResponse );
        return;
    }
    if ( strSubscriptionType.empty() )
        strSubscriptionType = "<empty>";
    SkaleServerOverride* pSO = pso();
    if ( pSO->opts_.isTraceCalls_ )
        BOOST_LOG( m_loggerError )
            << getRelay().nfoGetSchemeUC() << "/" << getRelay().serverIndex() << desc() << " "
            << "error in eth_subscribe"
            << " rpc method, missing valid subscription type in parameters, was "
               "specifiedL " +
                   strSubscriptionType;
    json joError = json::object();
    joError["code"] = -32603;
    joError["message"] =
        "error in \"eth_subscribe\" rpc method, missing valid subscription type in parameters, was "
        "specified: " +
        strSubscriptionType;
    joResponse["error"] = joError;
}

void SkaleWsPeer::eth_subscribe_logs(
    e_server_mode_t /*esm*/, const nlohmann::json& joRequest, nlohmann::json& joResponse ) {
    SkaleServerOverride* pSO = pso();
    try {
        const nlohmann::json& jarrParams = joRequest["params"];
        dev::eth::LogFilter logFilter;
        bool bHaveLogFilter = false;
        size_t idxParam, cntParams = jarrParams.size();
        for ( idxParam = 0; idxParam < cntParams; ++idxParam ) {
            const nlohmann::json& joParamItem = jarrParams[idxParam];
            if ( joParamItem.is_string() )
                continue;
            if ( joParamItem.is_object() ) {
                if ( !bHaveLogFilter ) {
                    bHaveLogFilter = true;
                    logFilter = skale::server::helper::toLogFilter( joParamItem );
                }
            }
        }  // for ( idxParam = 0; idxParam < cntParams; ++idxParam )
        skutils::retain_release_ptr< SkaleWsPeer > pThis( this );
        dev::eth::fnClientWatchHandlerMulti_t fnOnSunscriptionEvent;
        fnOnSunscriptionEvent += [this, pThis]( unsigned iw ) -> void {
            skutils::dispatch::async( "logs-rethread", [this, pThis, iw]() -> void {
                skutils::dispatch::async( pThis->m_strPeerQueueID, [this, pThis, iw]() -> void {
                    dev::eth::LocalisedLogEntries le = pThis->ethereum()->checkWatch( iw );
                    nlohmann::json joResult = skale::server::helper::toJsonByBlock( le );

                    if ( !joResult.is_array() )
                        throw std::runtime_error( "Log entries should be array" );
                    for ( const auto& joRW : joResult ) {
                        if ( joRW.count( "logs" ) > 0 && joRW.count( "blockHash" ) > 0 &&
                             joRW.count( "blockNumber" ) > 0 ) {
                            const std::string strBlockHash = joRW["blockHash"].get< std::string >();
                            std::string strBlockNumber = joRW["blockNumber"].get< std::string >();
                            const nlohmann::json& joResultLogs = joRW["logs"];
                            if ( !joResultLogs.is_array() )
                                throw std::runtime_error( "Result logs should be array" );
                            for ( const auto& joWalk : joResultLogs ) {
                                if ( !joWalk.is_object() )
                                    continue;
                                nlohmann::json joLog = joWalk;  // copy
                                joLog["blockHash"] = strBlockHash;
                                joLog["blockNumber"] = strBlockNumber;
                                nlohmann::json joParams = nlohmann::json::object();
                                joParams["subscription"] = dev::toJS( iw );
                                joParams["result"] = joLog;
                                nlohmann::json joNotification = nlohmann::json::object();
                                joNotification["jsonrpc"] = "2.0";
                                joNotification["method"] = "eth_subscription";
                                joNotification["params"] = joParams;
                                std::string strNotification = joNotification.dump();
                                const SkaleServerOverride* pSO = pThis->pso();
                                if ( pSO->opts_.isTraceCalls_ )
                                    BOOST_LOG( m_loggerDebug )
                                        << pThis->getRelay().nfoGetSchemeUC()
                                        << " <<< " + pThis->getRelay().nfoGetSchemeUC()
                                        << "/TX <<< " << pThis->desc() << " <<< "
                                        << pThis->implPreformatTrafficJsonMessage(
                                               strNotification, false );
                                bool bMessageSentOK = false;
                                try {
                                    bMessageSentOK = const_cast< SkaleWsPeer* >( pThis.get() )
                                                         ->sendMessage( skutils::tools::trim_copy(
                                                             strNotification ) );
                                    if ( !bMessageSentOK )
                                        throw std::runtime_error(
                                            "eth_subscription/logs failed to sent message" );
                                } catch ( std::exception& ex ) {
                                    BOOST_LOG( m_loggerError )
                                        << pThis->getRelay().nfoGetSchemeUC() << "/"
                                        << pThis->getRelay().serverIndex() << ": " << pThis->desc()
                                        << " error in "
                                        << "eth_subscription/logs"
                                        << " will uninstall watcher callback "
                                           "because of exception: "
                                        << ex.what();
                                } catch ( ... ) {
                                    BOOST_LOG( m_loggerError )
                                        << pThis->getRelay().nfoGetSchemeUC() << "/"
                                        << pThis->getRelay().serverIndex() << ": " << pThis->desc()
                                        << " error in "
                                        << "eth_subscription/logs"
                                        << " will uninstall watcher callback "
                                           "because of unknown exception";
                                }
                                if ( !bMessageSentOK ) {
                                    pThis->ethereum()->uninstallWatch( iw );
                                }
                            }
                        }
                    }
                } );
            } );
        };
        unsigned iw = ethereum()->installWatch(
            logFilter, dev::eth::Reaping::Automatic, fnOnSunscriptionEvent, true );  // isWS = true
        setInstalledWatchesLogs_.insert( iw );
        string strIW = dev::toJS( iw );
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerTrace )
                << getRelay().nfoGetSchemeUC() << "/" << getRelay().serverIndex() << desc() << " "
                << "eth_subscribe/logs rpc method installed watch " << strIW;
        joResponse["result"] = strIW;
    } catch ( const dev::eth::LogFilterTooBig& ) {
        json joError = json::object();
        joError["code"] = -32602;
        joError["message"] = "error in \"eth_subscribe/logs\" rpc method, filter is too big, at most " +
                             std::to_string( dev::eth::LogFilter::c_maxAddresses ) +
                             " addresses and " +
                             std::to_string( dev::eth::LogFilter::c_maxTopicsPerPosition ) +
                             " topics at each position are allowed";
        joResponse["error"] = joError;
        return;
    } catch ( const std::exception& ex ) {
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerError )
                << getRelay().nfoGetSchemeUC() + "/" + to_string( getRelay().serverIndex() )
                << desc() << " error in eth_subscribe/logs  rpc method:" << ex.what();
        json joError = json::object();
        joError["code"] = -32602;
        joError["message"] =
            std::string( "error in \"eth_subscribe/logs\" rpc method, exception: " ) + ex.what();
        joResponse["error"] = joError;
        return;
    } catch ( ... ) {
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerError )
                << getRelay().nfoGetSchemeUC() + "/" + to_string( getRelay().serverIndex() ) +
                       " error in eth_subscribe/logs" + " rpc method, unknown exception ";
        json joError = json::object();
        joError["code"] = -32602;
        joError["message"] = "error in \"eth_subscribe/logs\" rpc method, unknown exception";
        joResponse["error"] = joError;
        return;
    }
}

void SkaleWsPeer::eth_subscribe_newPendingTransactions(
    e_server_mode_t /*esm*/, const nlohmann::json& /*joRequest*/, nlohmann::json& joResponse ) {
    SkaleServerOverride* pSO = pso();
    try {
        skutils::retain_release_ptr< SkaleWsPeer > pThis( this );
        std::function< void( const unsigned& iw, const dev::eth::Transaction& t ) >
            fnOnSunscriptionEvent =
                [this, pThis]( const unsigned& iw, const dev::eth::Transaction& t ) -> void {
            skutils::dispatch::async( pThis->m_strPeerQueueID, [this, pThis, iw, t]() -> void {
                const SkaleServerOverride* pSO = pThis->pso();
                dev::h256 h = t.sha3();
                //
                nlohmann::json joParams = nlohmann::json::object();
                joParams["subscription"] =
                    dev::toJS( iw | SKALED_WS_SUBSCRIPTION_TYPE_NEW_PENDING_TRANSACTION );
                joParams["result"] = dev::toJS( h );  // h.hex()
                nlohmann::json joNotification = nlohmann::json::object();
                joNotification["jsonrpc"] = "2.0";
                joNotification["method"] = "eth_subscription";
                joNotification["params"] = joParams;
                std::string strNotification = joNotification.dump();
                if ( pSO->opts_.isTraceCalls_ ) {
                    BOOST_LOG( m_loggerDebug )
                        << pThis->getRelay().nfoGetSchemeUC() << ": "
                        << " <<< " << pThis->getRelay().serverIndex() << "/TX <<< " << pThis->desc()
                        << " <<< "
                        << pThis->implPreformatTrafficJsonMessage( strNotification, false );
                }
                bool bMessageSentOK = false;
                try {
                    bMessageSentOK =
                        const_cast< SkaleWsPeer* >( pThis.get() )
                            ->sendMessage( skutils::tools::trim_copy( strNotification ) );
                    if ( !bMessageSentOK )
                        throw std::runtime_error(
                            "eth_subscription/newPendingTransactions failed to sent message" );
                } catch ( std::exception& ex ) {
                    BOOST_LOG( m_loggerError )
                        << pThis->getRelay().nfoGetSchemeUC() << "/"
                        << pThis->getRelay().serverIndex() << ": " << pThis->desc() << " error in "
                        << "eth_subscription/newPendingTransactions"
                        << " will uninstall watcher callback because of exception: " << ex.what();
                } catch ( ... ) {
                    BOOST_LOG( m_loggerError )
                        << pThis->getRelay().nfoGetSchemeUC() + "/" +
                               std::to_string( pThis->getRelay().serverIndex() ) + ": "
                        << pThis->desc() + " " + "error in " +
                               "eth_subscription/newPendingTransactions" +
                               " will uninstall watcher callback because of unknown "
                               "exception";
                }
                if ( !bMessageSentOK ) {
                    pThis->ethereum()->uninstallNewPendingTransactionWatch( iw );
                }
                //} );
            } );
        };
        unsigned iw = ethereum()->installNewPendingTransactionWatch( fnOnSunscriptionEvent );
        setInstalledWatchesNewPendingTransactions_.insert( iw );
        iw |= SKALED_WS_SUBSCRIPTION_TYPE_NEW_PENDING_TRANSACTION;
        std::string strIW = dev::toJS( iw );
        if ( pSO->opts_.isTraceCalls_ ) {
            BOOST_LOG( m_loggerTrace ) << getLoggerName() << ": " << desc() << " "
                                       << "eth_subscribe/newPendingTransactions"
                                       << " rpc method did installed watch " << strIW;
        }
        joResponse["result"] = strIW;
    } catch ( const std::exception& ex ) {
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerError )
                << getRelay().nfoGetSchemeUC() + "/" + to_string( getRelay().serverIndex() )
                << ( desc() + " " + "error in " + "eth_subscribe/newPendingTransactions" +
                       " rpc method, exception " + ex.what() );
        json joError = json::object();
        joError["code"] = -32602;
        joError["message"] =
            string( "error in \"eth_subscribe/newPendingTransactions\" rpc method, exception: " ) +
            ex.what();
        joResponse["error"] = joError;
        return;
    } catch ( ... ) {
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerError )
                << getRelay().nfoGetSchemeUC() + "/" + to_string( getRelay().serverIndex() )
                << ( desc() + " " + "error in " + "eth_subscribe/newPendingTransactions" +
                       " rpc method, unknown exception " );
        json joError = json::object();
        joError["code"] = -32602;
        joError["message"] =
            "error in \"eth_subscribe/newPendingTransactions\" rpc method, unknown exception";
        joResponse["error"] = joError;
        return;
    }
}

void SkaleWsPeer::eth_subscribe_newHeads( e_server_mode_t /*esm*/, const json& /*joRequest*/,
    json& joResponse, bool bIncludeTransactions ) {
    SkaleServerOverride* pSO = pso();
    try {
        skutils::retain_release_ptr< SkaleWsPeer > pThis( this );
        std::function< void( const unsigned& iw, const dev::eth::Block& block ) >
            fnOnSunscriptionEvent = [this, pThis, bIncludeTransactions](
                                        const unsigned& iw, const dev::eth::Block& block ) -> void {
            skutils::dispatch::async( [this, pThis, iw, block, bIncludeTransactions]() -> void {
                const SkaleServerOverride* pSO = pThis->pso();
                dev::h256 h = block.info().hash();
                Json::Value jv;
                if ( bIncludeTransactions )
                    jv = dev::eth::toJson( pThis->ethereum()->blockInfo( h ),
                        pThis->ethereum()->blockDetails( h ), pThis->ethereum()->uncleHashes( h ),
                        pThis->ethereum()->transactions( h ), pThis->ethereum()->sealEngine() );
                else
                    jv = dev::eth::toJson( pThis->ethereum()->blockInfo( h ),
                        pThis->ethereum()->blockDetails( h ), pThis->ethereum()->uncleHashes( h ),
                        pThis->ethereum()->transactionHashes( h ),
                        pThis->ethereum()->sealEngine() );
                Json::FastWriter fastWriter;
                string s = fastWriter.write( jv );
                json joBlockDescription = json::parse( s );
                //
                json joParams = json::object();
                joParams["subscription"] = dev::toJS( iw | SKALED_WS_SUBSCRIPTION_TYPE_NEW_BLOCK );
                joParams["result"] = joBlockDescription;
                json joNotification = json::object();
                joNotification["jsonrpc"] = "2.0";
                joNotification["method"] = "eth_subscription";
                joNotification["params"] = joParams;
                string strNotification = joNotification.dump();
                if ( pSO->opts_.isTraceCalls_ )
                    BOOST_LOG( m_loggerDebug )
                        << pThis->getRelay().nfoGetSchemeUC() + ": "
                        << " <<< " + pThis->getRelay().nfoGetSchemeUC() + "/TX <<< " +
                               pThis->desc() + " <<< " +
                               pThis->implPreformatTrafficJsonMessage( strNotification, false );
                bool bMessageSentOK = false;
                try {
                    bMessageSentOK =
                        const_cast< SkaleWsPeer* >( pThis.get() )
                            ->sendMessage( skutils::tools::trim_copy( strNotification ) );
                    if ( !bMessageSentOK )
                        throw std::runtime_error(
                            "eth_subscription/newHeads failed to sent message" );
                } catch ( std::exception& ex ) {
                    BOOST_LOG( m_loggerError )
                        << pThis->getRelay().nfoGetSchemeUC() + "/" +
                               std::to_string( pThis->getRelay().serverIndex() ) + ": "
                        << ( pThis->desc() + " " + "error in " + "eth_subscription/newHeads" +

                               " will uninstall watcher callback because of exception: " +
                               ex.what() );
                } catch ( ... ) {
                    BOOST_LOG( m_loggerError )
                        << pThis->getRelay().nfoGetSchemeUC() + "/" +
                               std::to_string( pThis->getRelay().serverIndex() ) + ": "
                        << ( pThis->desc() + " " + "error in " + "eth_subscription/newHeads" +
                               " will uninstall watcher callback because of unknown "
                               "exception" );
                }
                if ( !bMessageSentOK ) {
                    pThis->ethereum()->uninstallNewBlockWatch( iw );
                }
                //} );
            } );
        };
        unsigned iw = ethereum()->installNewBlockWatch( fnOnSunscriptionEvent );
        setInstalledWatchesNewBlocks_.insert( iw );
        iw |= SKALED_WS_SUBSCRIPTION_TYPE_NEW_BLOCK;
        string strIW = dev::toJS( iw );
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerTrace )
                << getLoggerName() + ": "
                << desc() + " eth_subscribe/newHeads rpc method did installed watch " + strIW;
        joResponse["result"] = strIW;
    } catch ( const std::exception& ex ) {
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerError )
                << getLoggerName() + ": "
                << desc() + " error in eth_subscribe/newHeads( rpc method, exception " + ex.what();
        json joError = json::object();
        joError["code"] = -32602;
        joError["message"] =
            string( "error in \"eth_subscribe/newHeads(\" rpc method, exception: " ) + ex.what();
        joResponse["error"] = joError;
        return;
    } catch ( ... ) {
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerError )
                << getLoggerName() + ": "
                << desc() + " error in eth_subscribe/newHeads( rpc method, unknown exception ";
        json joError = json::object();
        joError["code"] = -32602;
        joError["message"] = "error in \"eth_subscribe/newHeads(\" rpc method, unknown exception";
        joResponse["error"] = joError;
        return;
    }
}

void SkaleWsPeer::eth_subscribe_skaleStats(
    e_server_mode_t /*esm*/, const json& joRequest, json& joResponse ) {
    SkaleServerOverride* pSO = pso();
    try {
        SkaleStatsSubscriptionManager::subscription_id_t idSubscription = 0;
        size_t nIntervalMilliseconds = 1000;
        if ( joRequest.count( "intervalMilliseconds" ) )
            nIntervalMilliseconds =
                skutils::tools::getFieldSafe< size_t >( joRequest, "intervalMilliseconds", 1000 );
        bool bWasSubscribed = pSO->subscribe( idSubscription, this, nIntervalMilliseconds );
        if ( !bWasSubscribed )
            throw std::runtime_error( "internal subscription error" );
        string strIW = dev::toJS( idSubscription | SKALED_WS_SUBSCRIPTION_TYPE_SKALE_STATS );
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerTrace )
                << getLoggerName() + ": "
                << desc() + " eth_subscribe/skaleStats rpc method did installed watch " + strIW;
        joResponse["result"] = strIW;
    } catch ( const std::exception& ex ) {
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerError )
                << getLoggerName() + ": "
                << desc() + " error in eth_subscribe/newHeads( rpc method, exception " + ex.what();
        json joError = json::object();
        joError["code"] = -32602;
        joError["message"] =
            string( "error in \"eth_subscribe/SkaleStats(\" rpc method, exception: " ) + ex.what();
        joResponse["error"] = joError;
        return;
    } catch ( ... ) {
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerError )
                << getLoggerName() + ": "
                << desc() + " error in eth_subscribe/newHeads( rpc method, unknown exception ";
        json joError = json::object();
        joError["code"] = -32602;
        joError["message"] = "error in \"eth_subscribe/SkaleStats(\" rpc method, unknown exception";
        joResponse["error"] = joError;
        return;
    }
}


void SkaleWsPeer::eth_unsubscribe(
    e_server_mode_t /*esm*/, const json& joRequest, json& joResponse ) {
    if ( !skale::server::helper::checkParamsIsArray( "eth_unsubscribe", joRequest, joResponse ) )
        return;
    SkaleServerOverride* pSO = pso();
    const json& jarrParams = joRequest["params"];
    size_t idxParam, cntParams = jarrParams.size();
    for ( idxParam = 0; idxParam < cntParams; ++idxParam ) {
        const json& joParamItem = jarrParams[idxParam];
        unsigned iw = unsigned( -1 );
        if ( joParamItem.is_string() ) {
            string strIW = skutils::tools::trim_copy( joParamItem.get< string >() );
            if ( !strIW.empty() )
                iw = unsigned( std::stoul( strIW.c_str(), nullptr, 0 ) );
        } else if ( joParamItem.is_number_integer() ) {
            iw = joParamItem.get< unsigned >();
        }
        if ( iw == unsigned( -1 ) ) {
            auto errMessage =
                "eth_unsubscribe rpc method, bad subscription ID " + joParamItem.dump();
            BOOST_LOG( m_loggerError ) << getLoggerName() << ": " << desc() << errMessage;
            json joError = json::object();
            joError["code"] = -32602;
            joError["message"] = errMessage;
            joResponse["error"] = joError;
            return;
        }
        unsigned x = ( iw & SKALED_WS_SUBSCRIPTION_TYPE_MASK );
        if ( x == SKALED_WS_SUBSCRIPTION_TYPE_NEW_PENDING_TRANSACTION ) {
            if ( setInstalledWatchesNewPendingTransactions_.find(
                     iw & ( ~( SKALED_WS_SUBSCRIPTION_TYPE_MASK ) ) ) ==
                 setInstalledWatchesNewPendingTransactions_.end() ) {
                string strIW = dev::toJS( iw );
                if ( pSO->opts_.isTraceCalls_ )
                    BOOST_LOG( m_loggerError )
                        << getLoggerName() + ": "
                        << desc() + " error in eth_unsubscribe/newPendingTransactionWatch" +
                               " rpc method, bad subscription ID " + strIW;
                json joError = json::object();
                joError["code"] = -32602;
                joError["message"] =
                    "error in \"eth_unsubscribe/newPendingTransactionWatch\" rpc method, ad "
                    "subscription ID " +
                    strIW;
                joResponse["error"] = joError;
                return;
            }
            ethereum()->uninstallNewPendingTransactionWatch( iw );
            setInstalledWatchesNewPendingTransactions_.erase(
                iw & ( ~( SKALED_WS_SUBSCRIPTION_TYPE_MASK ) ) );
        } else if ( x == SKALED_WS_SUBSCRIPTION_TYPE_NEW_BLOCK ) {
            if ( setInstalledWatchesNewBlocks_.find(
                     iw & ( ~( SKALED_WS_SUBSCRIPTION_TYPE_MASK ) ) ) ==
                 setInstalledWatchesNewBlocks_.end() ) {
                std::string strIW = dev::toJS( iw );
                if ( pSO->opts_.isTraceCalls_ )
                    BOOST_LOG( m_loggerError ) << getLoggerName() + ": "
                                               << desc() + " error in eth_unsubscribe/newHeads" +
                                                      " rpc method, bad subscription ID " + strIW;
                json joError = json::object();
                joError["code"] = -32602;
                joError["message"] =
                    "error in \"eth_unsubscribe/newHeads\" rpc method, ad subscription ID " + strIW;
                joResponse["error"] = joError;
                return;
            }
            ethereum()->uninstallNewBlockWatch( iw );
            setInstalledWatchesNewBlocks_.erase( iw & ( ~( SKALED_WS_SUBSCRIPTION_TYPE_MASK ) ) );
        } else if ( x == SKALED_WS_SUBSCRIPTION_TYPE_SKALE_STATS ) {
            SkaleStatsSubscriptionManager::subscription_id_t idSubscription =
                SkaleStatsSubscriptionManager::subscription_id_t(
                    iw & ( ~( SKALED_WS_SUBSCRIPTION_TYPE_SKALE_STATS ) ) );
            bool bWasUnsubscribed = pSO->unsubscribe( idSubscription );
            if ( !bWasUnsubscribed ) {
                string strIW = dev::toJS( iw );
                if ( pSO->opts_.isTraceCalls_ )
                    BOOST_LOG( m_loggerError ) << getLoggerName() + ": "
                                               << desc() + " error in eth_unsubscribe/newHeads" +
                                                      " rpc method, bad subscription ID " + strIW;
                json joError = json::object();
                joError["code"] = -32602;
                joError["message"] =
                    "error in \"eth_unsubscribe/skaleStats\" rpc method, ad subscription ID " +
                    strIW;
                joResponse["error"] = joError;
                return;
            }  // if ( !bWasUnsubscribed )
        } else {
            if ( setInstalledWatchesLogs_.find( iw ) == setInstalledWatchesLogs_.end() ) {
                std::string strIW = dev::toJS( iw );
                if ( pSO->opts_.isTraceCalls_ )
                    BOOST_LOG( m_loggerError ) << getLoggerName() + ": "
                                               << desc() + " error in eth_unsubscribe/logs" +
                                                      " rpc method, bad subscription ID " + strIW;
                json joError = json::object();
                joError["code"] = -32602;
                joError["message"] =
                    "error in \"eth_unsubscribe/logs\" rpc method, ad subscription ID " + strIW;
                joResponse["error"] = joError;
                return;
            }
            ethereum()->uninstallWatch( iw );
            setInstalledWatchesLogs_.erase( iw );
        }
    }
}

string SkaleWsPeer::implPreformatTrafficJsonMessage( const string& strJSON, bool isRequest ) const {
    return SkaleServerOverride::implPreformatTrafficJsonMessage( strJSON, isRequest );
}


SkaleRelayWS::SkaleRelayWS( int ipVer, const char* strBindAddr,
    const char* strScheme,  // "ws" or "wss"
    int nPort, e_server_mode_t esm, int nServerIndex, skutils::ws::basic_network_settings* pBNS )
    : skutils::ws::server( pBNS ),
      SkaleServerHelper( nServerIndex ),
      ipVer_( ipVer ),
      strBindAddr_( strBindAddr ),
      m_strScheme_( skutils::tools::to_lower( strScheme ) ),
      m_strSchemeUC( skutils::tools::to_upper( strScheme ) ),
      m_nPort( nPort ),
      esm_( esm ) {
    //
    if ( !strBindAddr_.empty() ) {
        if ( ipVer_ == 6 ) {
            if ( strBindAddr_ == "*" || strBindAddr_ == "::" || strBindAddr_ == "0:0:0:0:0:0:0:0" )
                strBindAddr_.clear();
        } else if ( ipVer_ == 4 ) {
            if ( strBindAddr_ == "*" || strBindAddr_ == "0.0.0.0" )
                strBindAddr_.clear();
        } else
            strBindAddr_.clear();
    }
    if ( !strBindAddr_.empty() ) {
        std::list< std::pair< string, string > > listIfaceInfos =
            skutils::network::get_machine_ip_addresses(
                ( ipVer_ == 6 ) ? false : true, ( ipVer_ == 6 ) ? true : false );
        strInterfaceName_ =
            skutils::network::find_iface_or_ip_address( listIfaceInfos, strBindAddr_.c_str() )
                .first;  // first-interface name, second-address
    }
    //
    onPeerInstantiate_ = [&]( skutils::ws::server& srv,
                             skutils::ws::hdl_t hdl ) -> skutils::ws::peer_ptr_t {
        SkaleWsPeer* pSkalePeer = nullptr;
        SkaleServerOverride* pSO = pso();
        if ( pSO->opts_.isTraceCalls_ )
            BOOST_LOG( m_loggerTrace ) << m_strSchemeUC + ": "
                                       << "Will instantiate new peer";
        if ( pSO->isShutdownMode() ) {
            BOOST_LOG( m_loggerWarning )
                << m_strSchemeUC + ": " + "/" + std::to_string( serverIndex() )
                << " >>> " + m_strSchemeUC + "/" + std::to_string( serverIndex() ) + "/RX >>> " +
                       "Skipping connection accept while in shutdown mode";
            return pSkalePeer;
        }
        pSkalePeer = new SkaleWsPeer( srv, hdl );
        pSkalePeer->m_pSSCTH = std::make_unique< SkaleServerConnectionsTrackHelper >( *pSO );
        if ( pSO->is_connection_limit_overflow() ) {
            delete pSkalePeer;
            pSkalePeer = nullptr;  // WS will just close connection after we return nullptr here
            pSO->on_connection_overflow_peer_closed(
                ipVer, m_strSchemeUC.c_str(), serverIndex(), nPort, esm_ );
        }
        return pSkalePeer;
    };
    onPeerRegister_ = [&]( skutils::ws::peer_ptr_t& pPeer ) -> void {
        SkaleWsPeer* pSkalePeer = dynamic_cast< SkaleWsPeer* >( pPeer );
        if ( pSkalePeer == nullptr ) {
            pPeer->close( "server too busy" );
            return;
        }
        lock_type lock( mtxAllPeers() );
        m_mapAllPeers[pSkalePeer->m_strPeerQueueID] = pSkalePeer;
    };
    onPeerUnregister_ = [&]( skutils::ws::peer_ptr_t& pPeer ) -> void {
        SkaleWsPeer* pSkalePeer = dynamic_cast< SkaleWsPeer* >( pPeer );
        if ( pSkalePeer == nullptr )
            return;
        lock_type lock( mtxAllPeers() );
        m_mapAllPeers.erase( pSkalePeer->m_strPeerQueueID );
    };
}


dev::Logger SkaleWsPeer::getLoggerFromWsMsgType( skutils::ws::e_ws_log_message_type_t eWSLMT ) {
    switch ( eWSLMT ) {
    case skutils::ws::e_ws_log_message_type_t::eWSLMT_debug:
        return m_loggerDebug;
    case skutils::ws::e_ws_log_message_type_t::eWSLMT_info:
        return m_loggerInfo;
    case skutils::ws::e_ws_log_message_type_t::eWSLMT_warning:
        return m_loggerWarning;
    case skutils::ws::e_ws_log_message_type_t::eWSLMT_error:
        return m_loggerError;
    default:
        return m_loggerTrace;
    }
}

SkaleRelayWS::~SkaleRelayWS() {}


void SkaleRelayWS::run( skutils::ws::fn_continue_status_flag_t fnContinueStatusFlag ) {
    m_isInLoop = true;
    try {
        if ( service_mode_supported() )
            service( fnContinueStatusFlag );
        else {
            while ( true ) {
                poll( fnContinueStatusFlag );
                if ( fnContinueStatusFlag ) {
                    if ( !fnContinueStatusFlag() )
                        break;
                }
            }
        }
    } catch ( ... ) {
    }
    m_isInLoop = false;
}

void SkaleRelayWS::waitWhileInLoop() {
    while ( isInLoop() )
        std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
}

bool SkaleRelayWS::start( SkaleServerOverride* pSO ) {
    SkaleRelayWS* pThis = this;
    stop();
    m_pSO = pSO;
    server_disable_ipv6_ = ( ipVer_ == 6 ) ? false : true;
    if ( !strBindAddr_.empty() && strInterfaceName_.empty() ) {
        // lws listens on every interface when it gets no interface name
        BOOST_LOG( m_loggerError ) << m_strSchemeUC + ": ERROR: no network interface has address " +
                                          strBindAddr_ + ", server on port " +
                                          std::to_string( m_nPort ) + " is not started";
        return false;
    }
    BOOST_LOG( m_loggerDebug ) << m_strSchemeUC + ": "
                               << ( "Will start server on port " + std::to_string( m_nPort ) );
    if ( !open( m_strScheme_, m_nPort,
             ( !strInterfaceName_.empty() ) ? strInterfaceName_.c_str() : nullptr ) ) {
        BOOST_LOG( m_loggerError )
            << m_strSchemeUC + ": "
            << +" ERROR:" << ( "Failed to start server on port " + std::to_string( m_nPort ) );

        return false;
    }
    std::thread( [pThis]() {
        pThis->m_isRunning = true;
        skutils::multithreading::threadNameAppender tn( "/" + pThis->m_strSchemeUC + "-listener" );
        try {
            pThis->run( [pThis]() -> bool {
                if ( !pThis->m_isRunning )
                    return false;
                const SkaleServerOverride* pSO = pThis->pso();
                if ( pSO->isShutdownMode() )
                    return false;
                return true;
            } );
        } catch ( ... ) {
        }
    } ).detach();
    BOOST_LOG( m_loggerDebug ) << m_strSchemeUC + ": "
                               << "Server started on port " + std::to_string( m_nPort );
    return true;
}
void SkaleRelayWS::stop() {
    if ( !isRunning() )
        return;
    m_isRunning = false;
    waitWhileInLoop();
}

dev::eth::Interface* SkaleRelayWS::ethereum() const {
    const SkaleServerOverride* pSO = pso();
    return pSO->ethereum();
}


SkaleRelayProxygenHTTP::SkaleRelayProxygenHTTP( SkaleServerOverride* pSO, int ipVer,
    const char* strBindAddr, int nPort, const char* cert_path, const char* private_key_path,
    const char* ca_path, int nServerIndex, e_server_mode_t esm, int32_t threads,
    int32_t threads_limit )
    : SkaleServerHelper( nServerIndex ),
      m_pSO( pSO ),
      ipVer_( ipVer ),
      strBindAddr_( strBindAddr ),
      nPort_( nPort ),
      m_bHelperIsSSL(
          ( cert_path && cert_path[0] && private_key_path && private_key_path[0] ) ? true : false ),
      esm_( esm ),
      cert_path_( cert_path ? cert_path : "" ),
      private_key_path_( private_key_path ? private_key_path : "" ),
      ca_path_( ca_path ? ca_path : "" ),
      threads_( threads ),
      threads_limit_( threads_limit ) {
    skutils::http_pg::pg_accumulate_entry pge = { ipVer_, strBindAddr_, nPort_,
        m_bHelperIsSSL ? cert_path_.c_str() : "", m_bHelperIsSSL ? private_key_path_.c_str() : "",
        m_bHelperIsSSL ? ca_path_.c_str() : "" };
    skutils::http_pg::pg_accumulate_add( pge );
}

SkaleRelayProxygenHTTP::~SkaleRelayProxygenHTTP() {
    stop();
}

bool SkaleRelayProxygenHTTP::is_running() const {
    return true;
}

void SkaleRelayProxygenHTTP::stop() {}


const double SkaleServerOverride::g_lfDefaultExecutionDurationMaxForPerformanceWarning =
    1.0;  // in seconds, default 1 second

SkaleServerOverride::SkaleServerOverride(
    std::shared_ptr< const dev::eth::ChainParams > chainParams, dev::eth::Interface* pEth,
    const opts_t& opts )
    : AbstractServerConnector(), chainParams_( chainParams ), pEth_( pEth ), opts_( opts ) {
    // proxygen-related init
    skutils::http_pg::init_logging( "skaled" );
    skutils::http_pg::install_logging_fail_func( []() -> void {
        dev::Logger logger{ createLogger( dev::VerbosityError, "SkaleServerOverride" ) };
        BOOST_LOG( logger ) << "CRITICAL ERROR: Proxygen abort handler called.";
    } );
}

SkaleServerOverride::~SkaleServerOverride() {}

dev::eth::Interface* SkaleServerOverride::ethereum() const {
    if ( !pEth_ ) {
        cerror << "SKALE server fatal error: no eth interface\n";
        cerror << DETAILED_ERROR;
        std::cerr.flush();
        std::terminate();
    }
    return pEth_;
}

const dev::eth::ChainParams& SkaleServerOverride::chainParams() const {
    CHECK_EXPRESSION( chainParams_ );
    return *chainParams_;
}

std::unique_ptr< dev::Logger > SkaleServerOverride::getLoggerFromMethodTraceVerbosity(
    const std::string& strMethod ) const {
    // skip if disabled completely
    if ( !this->opts_.isTraceCalls_ && !this->opts_.isTraceSpecialCalls_ )
        return nullptr;

    // skip these in any case
    if ( strMethod == "skale_stats" || strMethod == "skale_performanceTrackingStatus" ||
         strMethod == "skale_performanceTrackingStart" ||
         strMethod == "skale_performanceTrackingStop" ||
         strMethod == "skale_performanceTrackingFetch" )
        return nullptr;

    // print special
    if ( strMethod.find( "admin_" ) == 0 || strMethod.find( "miner_" ) == 0 ||
         strMethod.find( "personal_" ) == 0 || strMethod.find( "debug_" ) ) {
        return std::make_unique< dev::Logger >( m_loggerDebug );
    }

    if ( this->opts_.isTraceCalls_ )
        return std::make_unique< dev::Logger >( m_loggerTrace );

    return nullptr;
}

bool SkaleServerOverride::checkAdminOriginAllowed( const string& origin ) const {
    return chainParams().checkAdminOriginAllowed( origin );
}

jsonrpc::IClientConnectionHandler* SkaleServerOverride::GetHandler( const string& url ) {
    if ( jsonrpc::AbstractServerConnector::GetHandler() != nullptr )
        return AbstractServerConnector::GetHandler();
    std::map< string, jsonrpc::IClientConnectionHandler* >::iterator it =
        this->urlhandler.find( url );
    if ( it != this->urlhandler.end() )
        return it->second;
    return nullptr;
}

void SkaleServerOverride::logPerformanceWarning( double lfExecutionDuration, int ipVer,
    const char* strProtocol, int nServerIndex, e_server_mode_t esm, const char* strOrigin,
    const char* strMethod, const boost::json::value& joID ) {
    stringstream ssProtocol;
    strProtocol = ( strProtocol && strProtocol[0] ) ? strProtocol : "Unknown network protocol";
    ssProtocol << strProtocol;
    if ( ipVer > 0 )
        ssProtocol << "/IPv" << ipVer;
    if ( nServerIndex >= 0 )
        ssProtocol << "/" << nServerIndex;
    ssProtocol << "/" << esm2str( esm ) << ":";
    std::string strProtocolDescription = ssProtocol.str();

    std::string strCallID = boost::json::serialize( joID );
    BOOST_LOG( m_loggerWarning ) << strProtocolDescription + ": "
                                 << "Performance warning:"
                                 << " " << lfExecutionDuration << " seconds execution time for "
                                 << strMethod << " call with id =" << strCallID
                                 << " when called from origin " << strOrigin
                                 << "through server with index =" << nServerIndex;
}

void SkaleServerOverride::logTraceServerEvent( bool isError, int ipVer, const char* strProtocol,
    int nServerIndex, e_server_mode_t esm, const string& strMessage ) {
    if ( strMessage.empty() )
        return;
    stringstream ssProtocol;
    strProtocol = ( strProtocol && strProtocol[0] ) ? strProtocol : "Unknown network protocol";
    ssProtocol << strProtocol;
    if ( ipVer > 0 )
        ssProtocol << "/"
                   << "IPv" << ipVer;
    if ( nServerIndex >= 0 )
        ssProtocol << "/" << nServerIndex;
    ssProtocol << "/" << esm2str( esm );
    if ( isError )
        ssProtocol << " ERROR:";
    else
        ssProtocol << ":";

    string strProtocolDescription = ssProtocol.str();
    if ( isError )
        BOOST_LOG( m_loggerError ) << strProtocolDescription + ": " << strMessage;
    else
        BOOST_LOG( m_loggerDebug ) << strProtocolDescription + ": " << strMessage;
}

void SkaleServerOverride::logTraceServerTraffic( bool isRX, dev::Logger logger, int ipVer,
    const char* strProtocol, int nServerIndex, e_server_mode_t esm, const char* strOrigin,
    const string& strPayload ) {
    stringstream ssProtocol;
    string strProto = ( strProtocol && strProtocol[0] ) ? strProtocol : "Unknown network protocol";

    strOrigin = ( strOrigin && strOrigin[0] ) ? strOrigin : "unknown origin";
    string strErrorSuffix, strOriginSuffix, strDirect;
    if ( isRX ) {
        strDirect = " >>> ";
        ssProtocol << " >>> " + strProto;
        if ( ipVer > 0 )
            ssProtocol << "/"
                       << "IPv" << ipVer;
        if ( nServerIndex >= 0 )
            ssProtocol << "/" + std::to_string( nServerIndex );
        ssProtocol << "/" << esm2str( esm );
        ssProtocol << "/RX >>> ";
    } else {
        strDirect = " <<< ";
        ssProtocol << " <<< " + strProto;
        if ( ipVer > 0 )
            ssProtocol << "/IPv" << ipVer;
        if ( nServerIndex >= 0 )
            ssProtocol << "/" + std::to_string( nServerIndex );
        ssProtocol << "/" << esm2str( esm ) << "/TX <<< ";
    }
    strOriginSuffix = strOrigin;

    std::string strProtocolDescription = ssProtocol.str();

    BOOST_LOG( logger ) << strProtocolDescription + ": " << strErrorSuffix << strOriginSuffix
                        << strDirect << strPayload;
}

static void stat_check_port_availability_for_server_to_start_listen( int ipVer, const char* strAddr,
    int nPort, e_server_mode_t esm, const char* strProtocolName, int nServerIndex,
    SkaleServerOverride* pSO ) {
    pSO->logTraceServerEvent( false, ipVer, strProtocolName, nServerIndex, esm,
        "Will check port " + std::to_string( nPort ) + "/IPv" + std::to_string( ipVer ) + "/" +
            esm2str( esm ) + " availability for " + strProtocolName );
    skutils::network::sockaddr46 sa46;
    string strError =
        skutils::network::resolve_address_for_client_connection( ipVer, strAddr, sa46 );
    if ( !strError.empty() ) {
        throw std::runtime_error(
            string( "Failed to check " ) + strProtocolName +
            " server listen IP address availability for address " + strAddr + " on IPv" +
            to_string( ipVer ) + "/" + esm2str( esm ) +
            ", please check network interface with this IP address exist, error details: " +
            strError );
    }
    if ( is_tcp_port_listening( ipVer, sa46, nPort ) ) {
        throw std::runtime_error( string( "Cannot start " ) + strProtocolName +
                                  " server on address \"" + strAddr + "\", port " +
                                  to_string( nPort ) + ", IPv" + to_string( ipVer ) + "/" +
                                  esm2str( esm ) + " - port is already listening" );
    }
}

string hostname_to_ip( string hostname ) {
    struct hostent* he;
    struct in_addr** addr_list;
    int i;

    if ( ( he = gethostbyname( hostname.c_str() ) ) == NULL ) {
        return "";
    }

    addr_list = ( struct in_addr** ) he->h_addr_list;

    for ( i = 0; addr_list[i] != NULL; i++ ) {
        // Return the first one;
        return string( inet_ntoa( *addr_list[i] ) );
    }

    return "";
}

skutils::result_of_http_request SkaleServerOverride::implHandleHttpRequest(
    const boost::json::value& _joIn, const string& _protocol, int _serverIndex, string _origin,
    int _ipVer, int _port, e_server_mode_t _esm ) {
    skutils::result_of_http_request rslt;
    const bool isBatch = _joIn.is_array();
    const checked_calls_t checked = checkCalls( _joIn, maxCountInBatchJsonRpcRequest_ );
    if ( !checked.isValid )
        throw std::runtime_error( "Bad JSON RPC request: " + boost::json::serialize( _joIn ) );
    string strMethod = checked.method;

    skutils::url url_unddos_origin( _origin );
    const string str_unddos_origin = url_unddos_origin.host();

    static string mainnet_proxy_ip_address = hostname_to_ip( "api.skalenodes.com" );
    static string testnet_proxy_ip_address = hostname_to_ip( "testnet-api.skalenodes.com" );

    skutils::unddos::e_high_load_detection_result_t ehldr =
        skutils::unddos::e_high_load_detection_result_t::ehldr_no_error;
    if ( str_unddos_origin == mainnet_proxy_ip_address ||
         str_unddos_origin == testnet_proxy_ip_address ) {
        ehldr = skutils::unddos::e_high_load_detection_result_t::ehldr_no_error;
    } else {
        ehldr = unddos_.register_call_from_origin( str_unddos_origin, strMethod );
    }
    switch ( ehldr ) {
    case skutils::unddos::e_high_load_detection_result_t::ehldr_detected_ban_per_sec:  // ban by too
                                                                                       // high load
                                                                                       // per minute
    case skutils::unddos::e_high_load_detection_result_t::ehldr_detected_ban_per_min:  // ban by too
                                                                                       // high load
                                                                                       // per second
    case skutils::unddos::e_high_load_detection_result_t::ehldr_already_banned:  // still banned
    case skutils::unddos::e_high_load_detection_result_t::ehldr_bad_origin: {
        string reason_part =
            ( ehldr == skutils::unddos::e_high_load_detection_result_t::ehldr_bad_origin ) ?
                "bad origin" :
                "high load";
        throw std::runtime_error( "Banned due to " + reason_part +
                                  " JSON RPC request: " + boost::json::serialize( _joIn ) );
    }

    case skutils::unddos::e_high_load_detection_result_t::ehldr_no_error:
    default: {
        // no error
    } break;
    }
    string strBatchAnswer( "[" );
    std::unique_ptr< dev::Logger > logger;
    for ( const boost::json::value& call : callsOf( _joIn ) ) {
        const boost::json::object& joRequest = call.get_object();
        string strPerformanceQueueName =
            skutils::tools::format( "rpc/%s/%zu", _protocol.c_str(), _serverIndex );
        string strPerformanceActionName = skutils::tools::format(
            "%s task %zu, %s", _protocol.c_str(), nTaskNumberCall_++, strMethod.c_str() );


        auto beginTime = chrono::system_clock::now();
        SkaleServerConnectionsTrackHelper sscth( *this );
        strMethod = skutils::json_rpc::method_of( call );
        if ( logger = getLoggerFromMethodTraceVerbosity( strMethod ) )
            logTraceServerTraffic( true, *logger, _ipVer, _protocol.c_str(), _serverIndex, _esm,
                _origin.c_str(), implPreformatTrafficJsonMessage( call, true ) );
        std::string strResponse;
        // a call of a batch that ends with an exception is answered with the id of the last call
        auto fnAnswerError = [&]( const char* e ) {
            logTraceServerTraffic( false, m_loggerError, _ipVer, _protocol.c_str(), _serverIndex,
                _esm, _origin.c_str(), e );
            strResponse = skutils::json_rpc::error_answer( *checked.id, -32000, e );
        };

        try {
            if ( is_connection_limit_overflow() ) {
                on_connection_overflow_peer_closed(
                    _ipVer, _protocol.c_str(), _serverIndex, _port, _esm );
                throw std::runtime_error( "server too busy" );
            }
            if ( !handleAdminOriginFilter( strMethod, _origin ) ) {
                throw std::runtime_error( "origin not allowed for call attempt" );
            }
            jsonrpc::IClientConnectionHandler* handler = GetHandler( "/" );
            if ( handler == nullptr )
                throw std::runtime_error( "No client connection handler found" );
            if ( handleRequestWithBinaryAnswer( strMethod, joRequest, rslt.vecBytes_ ) ) {
                rslt.isBinary_ = true;
                return rslt;
            }
            if ( !handleProtocolSpecificRequest( _origin, _esm, strMethod, joRequest,
                     boost::json::object(), strResponse ) )
                handler->HandleRequest( boost::json::serialize( call ), strResponse );
            if ( strResponse.empty() )
                throw std::runtime_error( "No answer from JSON RPC handler" );
        } catch ( const std::exception& ex ) {
            fnAnswerError( ex.what() );
        } catch ( ... ) {
            fnAnswerError( "unknown exception in SkaleServerOverride" );
        }
        if ( logger )
            logTraceServerTraffic( false, *logger, _ipVer, _protocol.c_str(), _serverIndex, _esm,
                _origin.c_str(), implPreformatTrafficJsonMessage( strResponse, false ) );
        if ( isBatch )
            appendToBatch( strBatchAnswer, strResponse );
        else
            rslt.strOut_ = std::move( strResponse );
        uint64_t lfExecutionDuration =
            chrono::duration_cast< chrono::seconds >( chrono::system_clock::now() - beginTime )
                .count();
        if ( lfExecutionDuration >= opts_.lfExecutionDurationMaxForPerformanceWarning_ )
            logPerformanceWarning( lfExecutionDuration, _ipVer, _protocol.c_str(), _serverIndex,
                _esm, _origin.c_str(), strMethod.c_str(), *checked.id );
    }
    if ( isBatch )
        rslt.strOut_ = std::move( strBatchAnswer += ']' );
    return rslt;
}


bool SkaleServerOverride::implStartListening(  // web socket
    std::shared_ptr< SkaleRelayWS >& pSrv, int ipVer, const string& strAddr, int nPort,
    const string& strPathSslKey, const string& strPathSslCert, const string& /*strPathSslCA*/,
    int nServerIndex, e_server_mode_t esm ) {
    bool bIsSSL = false;
    if ( ( !strPathSslKey.empty() ) && ( !strPathSslCert.empty() ) )
        bIsSSL = true;
    try {
        implStopListening( pSrv, ipVer, bIsSSL, esm );
        if ( strAddr.empty() || nPort <= 0 )
            return true;
        logTraceServerEvent( false, ipVer, bIsSSL ? "WSS" : "WS", nServerIndex, esm,
            "starting " + std::string( bIsSSL ? "WSS" : "WS" ) + "/" +
                std::to_string( nServerIndex ) + "/" + esm2str( esm ) + " server on address " +
                strAddr + " and port " + std::to_string( nPort ) + "..." );
        pSrv.reset( new SkaleRelayWS(
            ipVer, strAddr.c_str(), bIsSSL ? "wss" : "ws", nPort, esm, nServerIndex, &bns4ws_ ) );
        if ( bIsSSL ) {
            pSrv->strCertificateFile_ = strPathSslCert;
            pSrv->strPrivateKeyFile_ = strPathSslKey;
        }
        // check if somebody is already listening
        stat_check_port_availability_for_server_to_start_listen(
            ipVer, strAddr.c_str(), nPort, esm, bIsSSL ? "WSS" : "WS", pSrv->serverIndex(), this );
        // make server listen in its dedicated thread
        if ( !pSrv->start( this ) )
            throw std::runtime_error( "Failed to start server" );
        BOOST_LOG( m_loggerTrace ) << "Started server";

        return true;
    } catch ( const std::exception& ex ) {
        BOOST_LOG( m_loggerError ) << "FAILED to start server: " << ex.what();
    } catch ( ... ) {
        BOOST_LOG( m_loggerError ) << "FAILED to start  server: unknown exception";
    }
    try {
        implStopListening( pSrv, ipVer, bIsSSL, esm );
    } catch ( ... ) {
    }
    return false;
}

bool SkaleServerOverride::implStartListening(  // proxygen HTTP
    std::shared_ptr< SkaleRelayProxygenHTTP >& pSrv, int ipVer, const string& strAddr, int nPort,
    const string& strPathSslKey, const string& strPathSslCert, const string& strPathSslCA,
    int nServerIndex, e_server_mode_t esm, int32_t threads, int32_t threads_limit ) {
    bool bIsSSL = false;
    SkaleServerOverride* pSO = this;
    if ( ( !strPathSslKey.empty() ) && ( !strPathSslCert.empty() ) )
        bIsSSL = true;
    try {
        implStopListening( pSrv, ipVer, bIsSSL, esm );
        if ( strAddr.empty() || nPort <= 0 )
            return true;
        BOOST_LOG( m_loggerTrace )
            << "starting proxygen" << ( bIsSSL ? "HTTPS" : "HTTP" ) << "/" << nServerIndex << "/"
            << esm2str( esm ) << " server on address " << strAddr << " and port " << nPort;


        // check if somebody is already listening
        stat_check_port_availability_for_server_to_start_listen(
            ipVer, strAddr.c_str(), nPort, esm, bIsSSL ? "HTTPS" : "HTTP", nServerIndex, this );
        //
        pSrv.reset( new SkaleRelayProxygenHTTP( pSO, ipVer, strAddr.c_str(), nPort,
            strPathSslCert.c_str(), strPathSslKey.c_str(), strPathSslCA.c_str(), nServerIndex, esm,
            threads, threads_limit ) );
        // cher server listen in its dedicated thread(s)
        if ( !pSrv->is_running() )
            throw std::runtime_error( "failed to start proxygen server instance" );
        BOOST_LOG( m_loggerTrace ) << "Started server";
        return true;
    } catch ( const std::exception& ex ) {
        BOOST_LOG( m_loggerError ) << "Failed to start proxygen" << ex.what();
    } catch ( ... ) {
        BOOST_LOG( m_loggerError ) << "Failed to start proxygen: unknown exception";
    }
    try {
        implStopListening( pSrv, ipVer, bIsSSL, esm );
    } catch ( ... ) {
    }
    return false;
}


bool SkaleServerOverride::implStopListening(  // web socket
    std::shared_ptr< SkaleRelayWS >& pSrv, int ipVer, bool bIsSSL, e_server_mode_t esm ) {
    try {
        if ( !pSrv )
            return true;
        const net_bind_opts_t& bo = ( esm == e_server_mode_t::esm_standard ) ?
                                        opts_.netOpts_.bindOptsStandard_ :
                                        opts_.netOpts_.bindOptsInformational_;
        int nServerIndex = pSrv->serverIndex();
        string strAddr = ( ipVer == 4 ) ? ( bIsSSL ? bo.strAddrWSS4_ : bo.strAddrWS4_ ) :
                                          ( bIsSSL ? bo.strAddrWSS6_ : bo.strAddrWS6_ );
        int nPort = ( ( ipVer == 4 ) ? ( bIsSSL ? bo.nBasePortWSS4_ : bo.nBasePortWS4_ ) :
                                       ( bIsSSL ? bo.nBasePortWSS6_ : bo.nBasePortWS6_ ) ) +
                    nServerIndex;
        if ( pSrv->isRunning() )
            pSrv->stop();
        pSrv.reset();

    } catch ( ... ) {
    }
    return true;
}

bool SkaleServerOverride::implStopListening(  // proxygen HTTP
    std::shared_ptr< SkaleRelayProxygenHTTP >& pSrv, int ipVer, bool bIsSSL, e_server_mode_t esm ) {
    try {
        if ( !pSrv )
            return true;
        if ( !pSrv->is_running() )
            return true;
        const net_bind_opts_t& bo = ( esm == e_server_mode_t::esm_standard ) ?
                                        opts_.netOpts_.bindOptsStandard_ :
                                        opts_.netOpts_.bindOptsInformational_;
        int nServerIndex = pSrv->serverIndex();
        string strAddr = ( ipVer == 4 ) ? ( bIsSSL ? bo.strAddrHTTPS4_ : bo.strAddrHTTP4_ ) :
                                          ( bIsSSL ? bo.strAddrHTTPS6_ : bo.strAddrHTTP6_ );
        int nPort = ( ( ipVer == 4 ) ? ( bIsSSL ? bo.nBasePortHTTPS4_ : bo.nBasePortHTTP4_ ) :
                                       ( bIsSSL ? bo.nBasePortHTTPS6_ : bo.nBasePortHTTP6_ ) ) +
                    nServerIndex;
        BOOST_LOG( m_loggerTrace ) << "Will stop proxygen" << ( bIsSSL ? "HTTPS" : "HTTP" )
                                   << "server on address " << strAddr << " and port " << nPort;
        pSrv->stop();
        pSrv.reset();
        BOOST_LOG( m_loggerTrace ) << "Stopped proxygen server";

    } catch ( ... ) {
    }
    return true;
}

bool SkaleServerOverride::StartListening( e_server_mode_t esm ) {
    m_bShutdownMode = false;
    const net_bind_opts_t& bo = ( esm == e_server_mode_t::esm_standard ) ?
                                    opts_.netOpts_.bindOptsStandard_ :
                                    opts_.netOpts_.bindOptsInformational_;
    size_t nServerIndex;

    std::list< std::shared_ptr< SkaleRelayWS > >& serversWS4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWS4std_ : serversWS4nfo_;
    if ( 0 <= bo.nBasePortWS4_ && bo.nBasePortWS4_ <= 65535 &&
         bo.nBasePortWS4_ != bo.nBasePortHTTP4_ && bo.nBasePortWS4_ != bo.nBasePortHTTPS4_ ) {
        for ( nServerIndex = 0; nServerIndex < bo.cntServers_; ++nServerIndex ) {
            std::shared_ptr< SkaleRelayWS > pServer;
            if ( !implStartListening(  // web socket
                     pServer, 4, bo.strAddrWS4_, bo.nBasePortWS4_ + nServerIndex, "", "", "",
                     nServerIndex, esm ) )
                return false;
            serversWS4.push_back( pServer );
        }
    }
    std::list< std::shared_ptr< SkaleRelayWS > >& serversWS6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWS6std_ : serversWS6nfo_;
    if ( 0 <= bo.nBasePortWS6_ && bo.nBasePortWS6_ <= 65535 &&
         bo.nBasePortWS6_ != bo.nBasePortHTTP6_ && bo.nBasePortWS6_ != bo.nBasePortHTTPS6_ ) {
        for ( nServerIndex = 0; nServerIndex < bo.cntServers_; ++nServerIndex ) {
            std::shared_ptr< SkaleRelayWS > pServer;
            if ( !implStartListening(  // web socket
                     pServer, 6, bo.strAddrWS6_, bo.nBasePortWS6_ + nServerIndex, "", "", "",
                     nServerIndex, esm ) )
                return false;
            serversWS6.push_back( pServer );
        }
    }
    std::list< std::shared_ptr< SkaleRelayWS > >& serversWSS4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWSS4std_ : serversWSS4nfo_;
    if ( 0 <= bo.nBasePortWSS4_ && bo.nBasePortWSS4_ <= 65535 &&
         ( !opts_.netOpts_.strPathSslKey_.empty() ) &&
         ( !opts_.netOpts_.strPathSslCert_.empty() ) && bo.nBasePortWSS4_ != bo.nBasePortWS4_ &&
         bo.nBasePortWSS4_ != bo.nBasePortHTTP4_ && bo.nBasePortWSS4_ != bo.nBasePortHTTPS4_ ) {
        for ( nServerIndex = 0; nServerIndex < bo.cntServers_; ++nServerIndex ) {
            std::shared_ptr< SkaleRelayWS > pServer;
            if ( !implStartListening(  // web socket
                     pServer, 4, bo.strAddrWSS4_, bo.nBasePortWSS4_ + nServerIndex,
                     opts_.netOpts_.strPathSslKey_, opts_.netOpts_.strPathSslCert_,
                     opts_.netOpts_.strPathSslCA_, nServerIndex, esm ) )
                return false;
            serversWSS4.push_back( pServer );
        }
    }
    std::list< std::shared_ptr< SkaleRelayWS > >& serversWSS6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWSS6std_ : serversWSS6nfo_;
    if ( 0 <= bo.nBasePortWSS6_ && bo.nBasePortWSS6_ <= 65535 &&
         ( !opts_.netOpts_.strPathSslKey_.empty() ) &&
         ( !opts_.netOpts_.strPathSslCert_.empty() ) && bo.nBasePortWSS6_ != bo.nBasePortWS6_ &&
         bo.nBasePortWSS6_ != bo.nBasePortHTTP6_ && bo.nBasePortWSS6_ != bo.nBasePortHTTPS6_ ) {
        for ( nServerIndex = 0; nServerIndex < bo.cntServers_; ++nServerIndex ) {
            std::shared_ptr< SkaleRelayWS > pServer;
            if ( !implStartListening(  // web socket
                     pServer, 6, bo.strAddrWSS6_, bo.nBasePortWSS6_ + nServerIndex,
                     opts_.netOpts_.strPathSslKey_, opts_.netOpts_.strPathSslCert_,
                     opts_.netOpts_.strPathSslCA_, nServerIndex, esm ) )
                return false;
            serversWSS6.push_back( pServer );
        }
    }

    std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTP4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTP4std_ :
                                                   serversProxygenHTTP4nfo_;
    if ( 0 <= bo.nBasePortHTTP4_ && bo.nBasePortHTTP4_ <= 65535 ) {
        for ( nServerIndex = 0; nServerIndex < bo.cntServers_; ++nServerIndex ) {
            std::shared_ptr< SkaleRelayProxygenHTTP > pServer;
            if ( !implStartListening(  // proxygen HTTP
                     pServer, 4, bo.strAddrHTTP4_, bo.nBasePortHTTP4_ + nServerIndex, "", "", "",
                     nServerIndex, esm, pg_threads_, pg_threads_limit_ ) )
                return false;
            serversProxygenHTTP4.push_back( pServer );
        }
    }
    std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTP6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTP6std_ :
                                                   serversProxygenHTTP6nfo_;
    if ( 0 <= bo.nBasePortHTTP6_ && bo.nBasePortHTTP6_ <= 65535 ) {
        for ( nServerIndex = 0; nServerIndex < bo.cntServers_; ++nServerIndex ) {
            std::shared_ptr< SkaleRelayProxygenHTTP > pServer;
            if ( !implStartListening(  // proxygen HTTP
                     pServer, 6, bo.strAddrHTTP6_, bo.nBasePortHTTP6_ + nServerIndex, "", "", "",
                     nServerIndex, esm, pg_threads_, pg_threads_limit_ ) )
                return false;
            serversProxygenHTTP6.push_back( pServer );
        }
    }
    std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTPS4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTPS4std_ :
                                                   serversProxygenHTTPS4nfo_;
    if ( 0 <= bo.nBasePortHTTPS4_ && bo.nBasePortHTTPS4_ <= 65535 &&
         ( !opts_.netOpts_.strPathSslKey_.empty() ) &&
         ( !opts_.netOpts_.strPathSslCert_.empty() ) &&
         bo.nBasePortHTTPS4_ != bo.nBasePortHTTP4_ ) {
        for ( nServerIndex = 0; nServerIndex < bo.cntServers_; ++nServerIndex ) {
            std::shared_ptr< SkaleRelayProxygenHTTP > pServer;
            if ( !implStartListening(  // proxygen HTTP
                     pServer, 4, bo.strAddrHTTPS4_, bo.nBasePortHTTPS4_ + nServerIndex,
                     opts_.netOpts_.strPathSslKey_, opts_.netOpts_.strPathSslCert_,
                     opts_.netOpts_.strPathSslCA_, nServerIndex, esm, pg_threads_,
                     pg_threads_limit_ ) )
                return false;
            serversProxygenHTTPS4.push_back( pServer );
        }
    }
    std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTPS6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTPS6std_ :
                                                   serversProxygenHTTPS6nfo_;
    if ( 0 <= bo.nBasePortHTTPS6_ && bo.nBasePortHTTPS6_ <= 65535 &&
         ( !opts_.netOpts_.strPathSslKey_.empty() ) &&
         ( !opts_.netOpts_.strPathSslCert_.empty() ) &&
         bo.nBasePortHTTPS6_ != bo.nBasePortHTTP6_ ) {
        for ( nServerIndex = 0; nServerIndex < bo.cntServers_; ++nServerIndex ) {
            std::shared_ptr< SkaleRelayProxygenHTTP > pServer;
            if ( !implStartListening(  // proxygen HTTP
                     pServer, 6, bo.strAddrHTTPS6_, bo.nBasePortHTTPS6_ + nServerIndex,
                     opts_.netOpts_.strPathSslKey_, opts_.netOpts_.strPathSslCert_,
                     opts_.netOpts_.strPathSslCA_, nServerIndex, esm, pg_threads_,
                     pg_threads_limit_ ) )
                return false;
            serversProxygenHTTPS6.push_back( pServer );
        }
    }
    return true;
}

e_server_mode_t SkaleServerOverride::implGuessProxygenRequestESM(
    const string& strDstAddress, int nDstPort ) {
    e_server_mode_t esm = e_server_mode_t::esm_standard;
    if ( implGuessProxygenRequestESM( serversProxygenHTTP4std_, strDstAddress, nDstPort, esm ) )
        return esm;
    if ( implGuessProxygenRequestESM( serversProxygenHTTP6std_, strDstAddress, nDstPort, esm ) )
        return esm;
    if ( implGuessProxygenRequestESM( serversProxygenHTTPS4std_, strDstAddress, nDstPort, esm ) )
        return esm;
    if ( implGuessProxygenRequestESM( serversProxygenHTTPS6std_, strDstAddress, nDstPort, esm ) )
        return esm;
    if ( implGuessProxygenRequestESM( serversProxygenHTTP4nfo_, strDstAddress, nDstPort, esm ) )
        return esm;
    if ( implGuessProxygenRequestESM( serversProxygenHTTP6nfo_, strDstAddress, nDstPort, esm ) )
        return esm;
    if ( implGuessProxygenRequestESM( serversProxygenHTTPS4nfo_, strDstAddress, nDstPort, esm ) )
        return esm;
    if ( implGuessProxygenRequestESM( serversProxygenHTTPS6nfo_, strDstAddress, nDstPort, esm ) )
        return esm;
    BOOST_LOG( m_loggerWarning ) << ( "Failed to lookup ESM for " + strDstAddress + ":" +
                                      std::to_string( nDstPort ) );
    return e_server_mode_t::esm_standard;
}
bool SkaleServerOverride::implGuessProxygenRequestESM(
    std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& lst, const string& strDstAddress,
    int nDstPort, e_server_mode_t& esm ) {
    auto itWalk = lst.cbegin(), itEnd = lst.cend();
    for ( ; itWalk != itEnd; ++itWalk ) {
        auto pServer = ( *itWalk );
        if ( ( pServer->strBindAddr_ == strDstAddress || pServer->strBindAddr_ == "0.0.0.0" ||
                 pServer->strBindAddr_ == "::" ) &&
             pServer->nPort_ == nDstPort ) {
            esm = pServer->esm_;
            return true;
        }
    }
    return false;
}

skutils::result_of_http_request SkaleServerOverride::handleProxygenHttpRequest(
    const boost::json::value& joIn, const string& origin, int ipVer, const string& dstAddress,
    uint16_t dstPort ) {
    const std::string_view methodName = skutils::json_rpc::method_of( joIn );
    if ( methodName == "eth_getLogs" || methodName == "eth_getFilterLogs" ) {
        skutils::result_of_http_request rslt;
        rslt.strOut_ = handleHttpEthGetLogsRequest(
            joIn, string( methodName ), origin, ipVer, dstAddress, dstPort );
        return rslt;
    }
    if ( isShutdownMode() )
        throw std::runtime_error( "query was cancelled due to server shutdown mode" );
    skutils::url u( origin );
    string schemeUC = skutils::tools::to_upper( skutils::tools::trim_copy( u.scheme() ) );
    string portStringRepr = skutils::tools::trim_copy( u.port() );
    uint16_t port = 0;
    if ( portStringRepr.empty() ) {
        if ( schemeUC == "HTTPS" )
            port = 443;
        else
            port = 80;
    } else
        port = ( uint16_t ) atoi( u.port().c_str() );
    int serverIndex = 0;  // TO-FIX: detect server index here"
    e_server_mode_t esm = implGuessProxygenRequestESM( dstAddress, dstPort );
    skutils::result_of_http_request rslt =
        implHandleHttpRequest( joIn, schemeUC, serverIndex, origin, ipVer, port, esm );
    return rslt;
}

string SkaleServerOverride::handleHttpEthGetLogsRequest( const boost::json::value& request,
    const string& methodName, const string& origin, int ipVer, const string& dstAddress,
    uint16_t dstPort ) {
    const int internalErrorCode = -32603;
    if ( isShutdownMode() )
        return skutils::json_rpc::error_answer(
            "0xBADF00D", -32000, "query was cancelled due to server shutdown mode" );

    const std::unique_ptr< dev::Logger > logger = getLoggerFromMethodTraceVerbosity( methodName );
    auto fnTrace = [&]( bool isRX, const string& strPayload ) {
        skutils::url u( origin );
        const string schemeUC = skutils::tools::to_upper( skutils::tools::trim_copy( u.scheme() ) );
        logTraceServerTraffic( isRX, *logger, ipVer, schemeUC.c_str(), 0,
            implGuessProxygenRequestESM( dstAddress, dstPort ), origin.c_str(), strPayload );
    };
    if ( logger )
        fnTrace( true, implPreformatTrafficJsonMessage( request, true ) );

    const boost::json::object& joRequest = request.get_object();
    boost::json::object joResponse( joRequest.storage() );
    if ( const boost::json::value* id = skutils::json_rpc::id_of( request ) )
        joResponse["id"] = *id;
    joResponse["jsonrpc"] = "2.0";
    auto fnSetError = [&joResponse]( int code, std::string_view message ) {
        boost::json::object& joError = joResponse["error"].emplace_object();
        joError["code"] = code;
        joError["message"] = message;
    };
    try {
        const fn_jsonrpc_call_t& fn =
            methodName == "eth_getFilterLogs" ? opts_.fn_eth_getFilterLogs_ : opts_.fn_eth_getLogs_;
        fn( joRequest, joResponse );
    } catch ( const jsonrpc::JsonRpcException& ex ) {
        fnSetError( ex.GetCode(), ex.GetMessage() );
    } catch ( const std::exception& ex ) {
        fnSetError( internalErrorCode, ex.what() );
    } catch ( ... ) {
        fnSetError( internalErrorCode, "unknown exception" );
    }

    string strResponse = boost::json::serialize( joResponse );
    if ( logger )
        fnTrace( false, implPreformatTrafficJsonMessage( strResponse, false ) );
    return strResponse;
}

bool SkaleServerOverride::StartListening() {
    if ( StartListening( e_server_mode_t::esm_standard ) &&
         StartListening( e_server_mode_t::esm_informational ) ) {
        if ( skutils::http_pg::pg_accumulate_size() > 0 ) {
            skutils::http_pg::pg_on_request_handler_t fnHandler =
                [this]( const boost::json::value& request, const string& origin, int ipVer,
                    const string& dstAddress,
                    uint16_t dstPort ) -> skutils::result_of_http_request {
                return handleProxygenHttpRequest( request, origin, ipVer, dstAddress, dstPort );
            };

            m_proxygenServer =
                skutils::http_pg::pg_accumulate_start( fnHandler, pg_threads_, pg_threads_limit_ );
            skutils::http_pg::pg_accumulate_clear();
            if ( !m_proxygenServer ) {
                BOOST_LOG( m_loggerError ) << "Failed to start proxygen server";
                return false;
            }
        }
        return true;
    }
    return false;
}

bool SkaleServerOverride::StopListening( e_server_mode_t esm ) {
    bool bRetVal = true;
    if ( m_proxygenServer ) {
        skutils::http_pg::pg_stop( m_proxygenServer );
        m_proxygenServer = nullptr;
    }

    std::list< std::shared_ptr< SkaleRelayWS > >& serversWS4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWS4std_ : serversWS4nfo_;
    for ( auto pServer : serversWS4 ) {
        if ( !implStopListening( pServer, 4, false, esm ) )
            bRetVal = false;
    }
    serversWS4.clear();
    std::list< std::shared_ptr< SkaleRelayWS > >& serversWS6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWS6std_ : serversWS6nfo_;
    for ( auto pServer : serversWS6 ) {
        if ( !implStopListening( pServer, 6, false, esm ) )
            bRetVal = false;
    }
    serversWS6.clear();
    std::list< std::shared_ptr< SkaleRelayWS > >& serversWSS4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWSS4std_ : serversWSS4nfo_;
    for ( auto pServer : serversWSS4 ) {
        if ( !implStopListening( pServer, 4, true, esm ) )
            bRetVal = false;
    }
    serversWSS4.clear();
    std::list< std::shared_ptr< SkaleRelayWS > >& serversWSS6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWSS6std_ : serversWSS6nfo_;
    for ( auto pServer : serversWSS6 ) {
        if ( !implStopListening( pServer, 6, true, esm ) )
            bRetVal = false;
    }
    serversWSS6.clear();

    std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTP4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTP4std_ :
                                                   serversProxygenHTTP4nfo_;
    for ( auto pServer : serversProxygenHTTP4 ) {
        if ( !implStopListening( pServer, 4, false, esm ) )
            bRetVal = false;
    }
    serversProxygenHTTP4.clear();
    std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTP6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTP6std_ :
                                                   serversProxygenHTTP6nfo_;
    for ( auto pServer : serversProxygenHTTP6 ) {
        if ( !implStopListening( pServer, 6, false, esm ) )
            bRetVal = false;
    }
    serversProxygenHTTP6.clear();
    std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTPS4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTPS4std_ :
                                                   serversProxygenHTTPS4nfo_;
    for ( auto pServer : serversProxygenHTTPS4 ) {
        if ( !implStopListening( pServer, 4, true, esm ) )
            bRetVal = false;
    }
    serversProxygenHTTPS4.clear();
    std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTPS6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTPS6std_ :
                                                   serversProxygenHTTPS6nfo_;
    for ( auto pServer : serversProxygenHTTPS6 ) {
        if ( !implStopListening( pServer, 6, true, esm ) )
            bRetVal = false;
    }
    serversProxygenHTTPS6.clear();
    return bRetVal;
}
bool SkaleServerOverride::StopListening() {
    m_bShutdownMode = true;
    bool b1 = StopListening( e_server_mode_t::esm_standard );
    bool b2 = StopListening( e_server_mode_t::esm_informational );
    bool b = ( b1 && b2 ) ? true : false;
    return b;
}


int SkaleServerOverride::getServerPortStatusWS( int ipVer, e_server_mode_t esm ) const {
    const net_bind_opts_t& bo = ( esm == e_server_mode_t::esm_standard ) ?
                                    opts_.netOpts_.bindOptsStandard_ :
                                    opts_.netOpts_.bindOptsInformational_;
    const std::list< std::shared_ptr< SkaleRelayWS > >& serversWS4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWS4std_ : serversWS4nfo_;
    const std::list< std::shared_ptr< SkaleRelayWS > >& serversWS6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWS6std_ : serversWS6nfo_;
    for ( auto pServer : ( ( ipVer == 4 ) ? serversWS4 : serversWS6 ) ) {
        if ( pServer && pServer->isRunning() )
            return ( ( ipVer == 4 ) ? bo.nBasePortWS4_ : bo.nBasePortWS6_ ) +
                   pServer->serverIndex();
    }
    return -1;
}
int SkaleServerOverride::getServerPortStatusWSS( int ipVer, e_server_mode_t esm ) const {
    const net_bind_opts_t& bo = ( esm == e_server_mode_t::esm_standard ) ?
                                    opts_.netOpts_.bindOptsStandard_ :
                                    opts_.netOpts_.bindOptsInformational_;
    const std::list< std::shared_ptr< SkaleRelayWS > >& serversWSS4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWSS4std_ : serversWSS4nfo_;
    const std::list< std::shared_ptr< SkaleRelayWS > >& serversWSS6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversWSS6std_ : serversWSS6nfo_;
    for ( auto pServer : ( ( ipVer == 4 ) ? serversWSS4 : serversWSS6 ) ) {
        if ( pServer && pServer->isRunning() )
            return ( ( ipVer == 4 ) ? bo.nBasePortWSS4_ : bo.nBasePortWSS6_ ) +
                   pServer->serverIndex();
    }
    return -1;
}

int SkaleServerOverride::getServerPortStatusProxygenHTTP( int ipVer, e_server_mode_t esm ) const {
    const net_bind_opts_t& bo = ( esm == e_server_mode_t::esm_standard ) ?
                                    opts_.netOpts_.bindOptsStandard_ :
                                    opts_.netOpts_.bindOptsInformational_;
    const std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTP4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTP4std_ :
                                                   serversProxygenHTTP4nfo_;
    const std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTP6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTP6std_ :
                                                   serversProxygenHTTP6nfo_;
    for ( auto pServer : ( ( ipVer == 4 ) ? serversProxygenHTTP4 : serversProxygenHTTP6 ) ) {
        if ( pServer && pServer->is_running() )
            return ( ( ipVer == 4 ) ? bo.nBasePortHTTP4_ : bo.nBasePortHTTP6_ ) +
                   pServer->serverIndex();
    }
    return -1;
}
int SkaleServerOverride::getServerPortStatusProxygenHTTPS( int ipVer, e_server_mode_t esm ) const {
    const net_bind_opts_t& bo = ( esm == e_server_mode_t::esm_standard ) ?
                                    opts_.netOpts_.bindOptsStandard_ :
                                    opts_.netOpts_.bindOptsInformational_;
    const std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTPS4 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTPS4std_ :
                                                   serversProxygenHTTPS4nfo_;
    const std::list< std::shared_ptr< SkaleRelayProxygenHTTP > >& serversProxygenHTTPS6 =
        ( esm == e_server_mode_t::esm_standard ) ? serversProxygenHTTPS6std_ :
                                                   serversProxygenHTTPS6nfo_;
    for ( auto pServer : ( ( ipVer == 4 ) ? serversProxygenHTTPS4 : serversProxygenHTTPS6 ) ) {
        if ( pServer && pServer->is_running() )
            return ( ( ipVer == 4 ) ? bo.nBasePortHTTPS4_ : bo.nBasePortHTTPS6_ ) +
                   pServer->serverIndex();
    }
    return -1;
}

bool SkaleServerOverride::is_connection_limit_overflow() const {
    size_t cntConnectionsMax = size_t( opts_.netOpts_.cntConnectionsMax_ );
    if ( cntConnectionsMax == 0 )
        return false;
    size_t cntConnections = size_t( opts_.netOpts_.cntConnections_ );
    if ( cntConnections <= cntConnectionsMax )
        return false;
    return true;
}
void SkaleServerOverride::connection_counter_inc() {
    ++opts_.netOpts_.cntConnections_;
}
void SkaleServerOverride::connection_counter_dec() {
    --opts_.netOpts_.cntConnections_;
}
size_t SkaleServerOverride::max_connection_get() const {
    size_t cntConnectionsMax = size_t( opts_.netOpts_.cntConnectionsMax_ );
    return cntConnectionsMax;
}
void SkaleServerOverride::max_connection_set( size_t cntConnectionsMax ) {
    opts_.netOpts_.cntConnectionsMax_ = cntConnectionsMax;
}

void SkaleServerOverride::on_connection_overflow_peer_closed(
    int ipVer, const char* strProtocol, int nServerIndex, int nPort, e_server_mode_t esm ) {
    BOOST_LOG( m_loggerDebug ) << ipVer << " " << strProtocol << nServerIndex << "server on port "
                               << nPort << " closed peer because of connection limit overflow"
                               << ( int ) esm;
}

SkaleServerOverride& SkaleServerOverride::getSSO() {  // abstract in
                                                      // SkaleStatsSubscriptionManager
    return ( *this );
}

nlohmann::json SkaleServerOverride::provideSkaleStats() {  // abstract from
                                                           // dev::rpc::SkaleStatsProviderImpl
    nlohmann::json joStats = nlohmann::json::object();


    joStats["protocols"]["http"]["stats"] = stats::generate_subsystem_stats( "http:" );
    joStats["protocols"]["https"]["stats"] = stats::generate_subsystem_stats( "https:" );
    joStats["protocols"]["ws"]["stats"] = stats::generate_subsystem_stats( "ws:" );
    joStats["protocols"]["wss"]["stats"] = stats::generate_subsystem_stats( "wss:" );


    return joStats;
}

static string stat_prefix_align( const string& strSrc, size_t n, char ch ) {
    string strDst = strSrc;
    while ( strDst.length() < n )
        strDst.insert( 0, 1, ch );
    return strDst;
}

static string stat_encode_eth_call_data_chunck_address(
    const string& strSrc, size_t alignWithZerosTo = 64 ) {
    string strDst = strSrc;
    strDst = skutils::tools::replace_all_copy( strDst, "0x", "" );
    strDst = skutils::tools::replace_all_copy( strDst, "0X", "" );
    strDst = stat_prefix_align( strDst, alignWithZerosTo, '0' );
    return strDst;
}

void SkaleServerOverride::informational_eth_getBalance(
    const boost::json::object& joRequest, boost::json::object& joResponse ) {
    BOOST_LOG( m_loggerDebug ) << "Got call to informational version of eth_getBalance";

    auto pEthereum = ethereum();
    if ( !pEthereum )
        throw std::runtime_error( "internal error, no Ethereum interface found" );
    dev::eth::Client* pClient = dynamic_cast< dev::eth::Client* >( pEthereum );
    if ( !pClient )
        throw std::runtime_error( "internal error, no client interface found" );
    const boost::json::value* joParams = joRequest.if_contains( "params" );
    if ( !joParams || !joParams->is_array() )
        throw std::runtime_error( "\"params\" must be array for \"eth_getBalance\"" );
    const boost::json::array& jarrParams = joParams->get_array();
    if ( jarrParams.empty() )
        throw std::runtime_error( "\"params\" must be non-empty array for \"eth_getBalance\"" );
    if ( !jarrParams[0].is_string() )
        throw std::runtime_error( "\"params[0]\" must be address string for \"eth_getBalance\"" );
    string strAddress( jarrParams[0].get_string().c_str() );


    try {
        skutils::tools::replace_all( strAddress, "0x", "" );
        skutils::tools::replace_all( strAddress, "0X", "" );
        strAddress = skutils::tools::trim_copy( strAddress );
        // keccak256( "balanceOf(address)" ) =
        // "0x70a08231b98ef4ca268c9cc3f6b4590e4bfec28280db06bb5d45e689f2a360be", so function
        // signature is "0x70a08231"
        string strCallData = "0x70a08231";
        strCallData += stat_encode_eth_call_data_chunck_address( strAddress );
        Json::Value _jsonCallArgs;
        _jsonCallArgs["data"] = strCallData;
        _jsonCallArgs["to"] = opts_.strEthErc20Address_;

        // TODO: We ignore block number in order to be compatible with Metamask (SKALE-430).
        // Remove this temporary fix.
        string blockNumber = "latest";


#ifdef HISTORIC_STATE
        if ( jarrParams.size() > 1 ) {
            blockNumber = jarrParams[1].as_string().c_str();
        };
        auto bNumber = dev::eth::jsToBlockNumber( blockNumber );
#endif

        dev::eth::TransactionSkeleton t = dev::eth::toTransactionSkeleton( _jsonCallArgs );
        // setTransactionDefaults( t );
        dev::eth::ExecutionResult er =
            pClient->call( t.from, t.value, t.to, t.data, t.gas, t.gasPrice,
#ifdef HISTORIC_STATE
                bNumber,
#endif
                false, dev::eth::FudgeFactor::Lenient );

        string strRevertReason;
        if ( er.excepted == dev::eth::TransactionException::RevertInstruction ) {
            strRevertReason = skutils::eth::call_error_message_2_str( er.output );
            if ( strRevertReason.empty() )
                strRevertReason = "EVM revert instruction without description message";
            Json::FastWriter fastWriter;
            string strJSON = fastWriter.write( _jsonCallArgs );
            BOOST_LOG( m_loggerError )
                << "Error message from eth_call(): " << strRevertReason + ", with call arguments: "
                << strJSON << +", and using blockNumber" << blockNumber << DETAILED_ERROR;
            throw std::runtime_error( strRevertReason );
        }

        string strBallance = er.output.empty() ? "0x0" : dev::toJS( er.output );
        joResponse["result"] = strBallance;

    } catch ( const std::exception& ex ) {
        BOOST_LOG( m_loggerError ) << __FUNCTION__ << ex.what();
    } catch ( ... ) {
        BOOST_LOG( m_loggerError ) << __FUNCTION__ << "Unknown exception";
    }
}

bool SkaleServerOverride::handleRequestWithBinaryAnswer( const string& strMethod,
    const boost::json::object& joRequest, std::vector< uint8_t >& buffer ) {
    buffer.clear();
    if ( strMethod != "skale_downloadSnapshotFragment" || !opts_.fn_binary_snapshot_download_ )
        return false;
    const boost::json::value* joParams = joRequest.if_contains( "params" );
    const boost::json::value* isBinary =
        joParams && joParams->is_object() ? joParams->get_object().if_contains( "isBinary" ) :
                                            nullptr;
    if ( !isBinary )
        return false;
    if ( !isBinary->is_bool() )
        throw std::runtime_error( "\"isBinary\" must be boolean" );
    if ( !isBinary->get_bool() )
        return false;
    // snapshot code works on nlohmann::json
    buffer = opts_.fn_binary_snapshot_download_(
        nlohmann::json::parse( boost::json::serialize( *joParams ) ) );
    return true;
}

bool SkaleServerOverride::handleAdminOriginFilter(
    const string& strMethod, const string& strOriginURL ) {
    static const std::set< string > g_setAdminMethods = { "skale_getSnapshot",
        "skale_downloadSnapshotFragment" };
    if ( g_setAdminMethods.find( strMethod ) == g_setAdminMethods.end() )
        return true;  // not an admin methhod
    string origin = strOriginURL;
    try {
        skutils::url u( strOriginURL.c_str() );
        origin = u.host();
    } catch ( ... ) {
    }
    if ( !checkAdminOriginAllowed( origin ) )
        return false;
    return true;
}


bool SkaleServerOverride::handleProtocolSpecificRequest( const string& strOrigin,
    e_server_mode_t esm, const string& strMethod, const boost::json::object& joRequest,
    boost::json::value defaultResult, string& strResponse ) {
    const bool isInformational =
        esm == e_server_mode_t::esm_informational && strMethod == "eth_getBalance";
    const protocol_rpc_map_t::const_iterator itFind = g_protocol_rpc_map.find( strMethod );
    if ( !isInformational && itFind == g_protocol_rpc_map.end() )
        return false;

    boost::json::object joResponse( joRequest.storage() );
    joResponse["jsonrpc"] = "2.0";
    joResponse["id"] = joRequest.at( "id" );
    joResponse["result"] = std::move( defaultResult );

    if ( isInformational ) {
        informational_eth_getBalance( joRequest, joResponse );
    } else {
        auto beginTime = std::chrono::duration_cast< std::chrono::microseconds >(
            chrono::system_clock::now().time_since_epoch() );

        using dev::rpc::SkaleStats;
        SkaleStats::countCall( strOrigin, strMethod );

        try {
            ( opts_.*( itFind->second ) )( joRequest, joResponse );
        } catch ( ... ) {
            SkaleStats::countError( strOrigin, strMethod );
            throw;
        }

        SkaleStats::countAnswer( strOrigin, strMethod, beginTime );
    }

    strResponse = boost::json::serialize( joResponse );
    return true;
}

const SkaleServerOverride::protocol_rpc_map_t SkaleServerOverride::g_protocol_rpc_map = {
    { "eth_sendRawTransaction", &opts_t::fn_eth_sendRawTransaction_ },
    { "eth_getTransactionReceipt", &opts_t::fn_eth_getTransactionReceipt_ },
    { "eth_call", &opts_t::fn_eth_call_ },
    { "eth_getBalance", &opts_t::fn_eth_getBalance_ },
    { "eth_getStorageAt", &opts_t::fn_eth_getStorageAt_ },
    { "eth_getTransactionCount", &opts_t::fn_eth_getTransactionCount_ },
    { "eth_getCode", &opts_t::fn_eth_getCode_ },
    { "eth_getLogs", &opts_t::fn_eth_getLogs_ },
    { "eth_getFilterLogs", &opts_t::fn_eth_getFilterLogs_ }
};

string SkaleServerOverride::implPreformatTrafficJsonMessage(
    const string& strJSON, bool isRequest ) {
    boost::system::error_code ec;
    const boost::json::value jo = skutils::json_rpc::parse( strJSON, ec );
    if ( ec )
        return isRequest ? "bad JSON request" : "bad JSON response " + strJSON;
    return implPreformatTrafficJsonMessage( jo, isRequest );
}

string SkaleServerOverride::implPreformatTrafficJsonMessage(
    const boost::json::value& jo, bool isRequest ) {
    boost::json::value jo2 = jo;
    stat_transformJsonForLogOutput( jo2, isRequest, g_nMaxStringValueLengthForJsonLogs,
        g_nMaxStringValueLengthForTransactionParams );
    return boost::json::serialize( jo2 );
}

size_t SkaleServerOverride::g_nMaxStringValueLengthForJsonLogs = 200;
size_t SkaleServerOverride::g_nMaxStringValueLengthForTransactionParams = 64;

bool SkaleServerOverride::isValidRequestToTransformLogs( const boost::json::object& _request ) {
    const boost::json::value* method = _request.if_contains( "method" );
    const boost::json::value* params = _request.if_contains( "params" );
    return method && method->is_string() && method->get_string() == "eth_sendRawTransaction" &&
           params && params->is_array();
}

void SkaleServerOverride::stat_transformJsonForLogOutput( boost::json::value& jo,
    bool isRequest, size_t nMaxStringValueLengthForJsonLogs,
    size_t nMaxStringValueLengthForTransactionParams, size_t nCallIndent ) {
    const bool isLimitedForJsonLogs = nMaxStringValueLengthForJsonLogs != 0 &&
                                      nMaxStringValueLengthForJsonLogs != string::npos;
    const bool isLimitedForTransactionParams =
        nMaxStringValueLengthForTransactionParams != 0 &&
        nMaxStringValueLengthForTransactionParams != string::npos;
    if ( !isLimitedForJsonLogs && !isLimitedForTransactionParams )
        return;
    if ( jo.is_string() ) {
        shortenString( jo, nMaxStringValueLengthForJsonLogs );
        return;
    }
    if ( boost::json::array* jarr = jo.if_array() ) {
        if ( !isLimitedForJsonLogs ) {
            ++nCallIndent;
            for ( boost::json::value& joItem : *jarr )
                stat_transformJsonForLogOutput( joItem, isRequest,
                    nMaxStringValueLengthForJsonLogs, nMaxStringValueLengthForTransactionParams,
                    nCallIndent );
        }
        return;
    }
    boost::json::object* joObject = jo.if_object();
    if ( !joObject )
        return;
    ++nCallIndent;
    bool bSkipParams = false;
    if ( isLimitedForTransactionParams && nCallIndent == 1 && isRequest &&
         isValidRequestToTransformLogs( *joObject ) ) {
        bSkipParams = true;
        for ( boost::json::value& joParam : joObject->at( "params" ).get_array() )
            shortenString( joParam, nMaxStringValueLengthForTransactionParams );
    }
    if ( isLimitedForJsonLogs ) {
        for ( boost::json::key_value_pair& member : *joObject ) {
            if ( bSkipParams && member.key() == "params" )
                continue;
            stat_transformJsonForLogOutput( member.value(), isRequest,
                nMaxStringValueLengthForJsonLogs, nMaxStringValueLengthForTransactionParams,
                nCallIndent );
        }
    }
}
