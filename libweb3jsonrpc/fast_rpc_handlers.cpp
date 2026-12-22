#include "fast_rpc_handlers.h"

#include <libethcore/CommonJS.h>
#include <libethcore/Exceptions.h>
#include <libweb3jsonrpc/JsonHelper.h>

namespace {

namespace bj = boost::json;

constexpr int c_customErrorCode = -32004;

[[noreturn]] void throwInvalidParams() {
    throw jsonrpc::JsonRpcException( jsonrpc::Errors::ERROR_RPC_INVALID_PARAMS );
}

const bj::array& paramsOf( const bj::object& _request, size_t _count ) {
    const bj::value* params = _request.if_contains( "params" );
    if ( !params || !params->is_array() || params->get_array().size() != _count )
        throwInvalidParams();
    return params->get_array();
}

std::string stringOf( const bj::value& _param ) {
    if ( !_param.is_string() )
        throwInvalidParams();
    return _param.get_string().c_str();
}

void setError( bj::object& _response, const jsonrpc::JsonRpcException& _exception ) {
    _response.erase( "result" );
    bj::object error( _response.storage() );
    error["code"] = _exception.GetCode();
    error["message"] = _exception.GetMessage();
    if ( _exception.GetData() != Json::nullValue )
        error["data"] = _exception.GetData().asString();
    _response["error"] = std::move( error );
}

// _handler returns the "result" of a call, built in the storage it is given
template < class Handler >
SkaleServerOverride::fn_jsonrpc_call_t answering( Handler _handler ) {
    return [handler = std::move( _handler )]( const bj::object& _request, bj::object& _response ) {
        try {
            _response["result"] = handler( _request, _response.storage() );
        } catch ( const jsonrpc::JsonRpcException& ex ) {
            setError( _response, ex );
        } catch ( const dev::Exception& ) {
            setError( _response, jsonrpc::JsonRpcException(
                                     c_customErrorCode, dev::rpc::exceptionToErrorMessage() ) );
        }
    };
}

}  // namespace

void inject_fast_rpc_handlers( SkaleServerOverride::opts_t& serverOpts, dev::rpc::Eth* pEthFace ) {
    using Request = const bj::object&;
    using Storage = const bj::storage_ptr&;

    serverOpts.fn_eth_sendRawTransaction_ = answering( [=]( Request _request, Storage _storage ) {
        const bj::array& params = paramsOf( _request, 1 );
        return bj::value( pEthFace->eth_sendRawTransaction( stringOf( params[0] ) ), _storage );
    } );

    // TODO return error if hash length is wrong
    serverOpts.fn_eth_getTransactionReceipt_ =
        answering( [=]( Request _request, Storage _storage ) -> bj::value {
            const bj::array& params = paramsOf( _request, 1 );
            try {
                return dev::eth::toBoostJson(
                    pEthFace->eth_getTransactionReceipt( stringOf( params[0] ) ), _storage );
            } catch ( const std::invalid_argument& ) {
                return nullptr;  // not known transaction
            }
        } );

    // TODO detect wrong params
    serverOpts.fn_eth_call_ = answering( [=]( Request _request, Storage _storage ) {
        const bj::array& params = paramsOf( _request, 2 );
        if ( !params[0].is_object() )
            throwInvalidParams();
        std::string block = dev::eth::getBlockFromEIP1898Json( params[1] );
        dev::eth::TransactionSkeleton t = dev::eth::boostJsonToTransactionSkeleton( params[0] );
        return bj::value( pEthFace->eth_call( t, block ), _storage );
    } );

    serverOpts.fn_eth_getBalance_ = answering( [=]( Request _request, Storage _storage ) {
        const bj::array& params = paramsOf( _request, 2 );
        std::string address = stringOf( params[0] );
        std::string block = dev::eth::getBlockFromEIP1898Json( params[1] );
        return bj::value( pEthFace->eth_getBalance( address, block ), _storage );
    } );

    serverOpts.fn_eth_getStorageAt_ = answering( [=]( Request _request, Storage _storage ) {
        const bj::array& params = paramsOf( _request, 3 );
        std::string address = stringOf( params[0] );
        std::string position = stringOf( params[1] );
        std::string block = dev::eth::getBlockFromEIP1898Json( params[2] );
        return bj::value( pEthFace->eth_getStorageAt( address, position, block ), _storage );
    } );

    serverOpts.fn_eth_getTransactionCount_ = answering( [=]( Request _request, Storage _storage ) {
        const bj::array& params = paramsOf( _request, 2 );
        std::string address = stringOf( params[0] );
        std::string block = dev::eth::getBlockFromEIP1898Json( params[1] );
        return bj::value( pEthFace->eth_getTransactionCount( address, block ), _storage );
    } );

    serverOpts.fn_eth_getCode_ = answering( [=]( Request _request, Storage _storage ) {
        const bj::array& params = paramsOf( _request, 2 );
        std::string address = stringOf( params[0] );
        std::string block = dev::eth::getBlockFromEIP1898Json( params[1] );
        return bj::value( pEthFace->eth_getCode( address, block ), _storage );
    } );

    serverOpts.fn_eth_getLogs_ = answering( [=]( Request _request, Storage _storage ) {
        const bj::array& params = paramsOf( _request, 1 );
        if ( !params[0].is_object() )
            throwInvalidParams();
        return dev::toBoostJson( pEthFace->getLogs( params[0] ), _storage );
    } );

    serverOpts.fn_eth_getFilterLogs_ = answering( [=]( Request _request, Storage _storage ) {
        const bj::array& params = paramsOf( _request, 1 );
        return dev::toBoostJson( pEthFace->getFilterLogs( stringOf( params[0] ) ), _storage );
    } );
}
