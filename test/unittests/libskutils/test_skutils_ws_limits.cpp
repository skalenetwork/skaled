#include "test_skutils_helper.h"
#include <boost/test/unit_test.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <string>
#include <thread>

// Size limits of the WS server: incoming messages, and data that waits to be sent to a peer.
// The client side is a plain socket, so a test decides when, and whether, it reads.

namespace {

using namespace std::chrono_literals;
using steady_clock = std::chrono::steady_clock;

// The limits are process-wide defaults that a server copies when it starts. Tests change them
// and must give them back.
struct WsLimitsRestorer {
    skutils::ws::basic_network_settings& bns =
        skutils::ws::basic_network_settings::default_instance();
    const size_t maxMessageSize = bns.max_message_size_;
    const size_t maxSendQueueSize = bns.max_send_queue_size_;
    ~WsLimitsRestorer() {
        bns.max_message_size_ = maxMessageSize;
        bns.max_send_queue_size_ = maxSendQueueSize;
    }
};

// Answers every message right away, on the service thread, with the message itself
class LimitsTestPeer : public skutils::ws::peer {
public:
    LimitsTestPeer( skutils::ws::server& srv, const skutils::ws::hdl_t& hdl ) : peer( srv, hdl ) {}
    void onMessage( const std::string& msg, skutils::ws::opcv eOpCode ) override;
};

// Runs its service loop the way skaled does, in the default "simple" mode
class LimitsTestServer : public skutils::ws::server {
    std::atomic_bool isStopping_{ false }, isOpen_{ false }, isOpenFailed_{ false };
    std::thread thread_;

    void stopLoop() {
        isStopping_ = true;
        if ( isOpen_ )
            service_interrupt();
        if ( thread_.joinable() )
            thread_.join();
    }

public:
    explicit LimitsTestServer( int port ) {
        onPeerInstantiate_ = []( skutils::ws::server& srv,
                                 skutils::ws::hdl_t hdl ) -> skutils::ws::peer_ptr_t {
            return new LimitsTestPeer( srv, hdl );
        };
        thread_ = std::thread( [this, port]() {
            if ( !open( "ws", port ) ) {
                isOpenFailed_ = true;
                return;
            }
            isOpen_ = true;
            while ( !isStopping_ )
                poll( [this]() -> bool { return !isStopping_; } );
        } );
        const auto deadline = steady_clock::now() + 10s;
        while ( !isOpen_ && !isOpenFailed_ && steady_clock::now() < deadline )
            std::this_thread::sleep_for( 10ms );
        if ( !isOpen_ ) {
            stopLoop();
            BOOST_FAIL( "WS test server did not start on port " << port );
        }
    }
    ~LimitsTestServer() override {
        stopLoop();
        close();
    }
    size_t connectionCount() {
        skutils::ws::nlws::server_api& api = access_api();
        skutils::ws::nlws::server_api::lock_type lock( api.mtx_api() );
        return api.connections_.size();
    }
    // the first connection, there is one in the tests that ask
    skutils::ws::hdl_t firstConnection() {
        skutils::ws::nlws::server_api& api = access_api();
        skutils::ws::nlws::server_api::lock_type lock( api.mtx_api() );
        BOOST_REQUIRE( !api.connections_.empty() );
        return api.connections_.begin()->first;
    }
    // bytes waiting to be sent, to all peers
    size_t queuedBytes() {
        skutils::ws::nlws::server_api& api = access_api();
        skutils::ws::nlws::server_api::lock_type lock( api.mtx_api() );
        size_t cnt = 0;
        for ( const auto& entry : api.connections_ )
            if ( entry.second )
                cnt += entry.second->cntQueuedBytes_;
        return cnt;
    }
    // true if the count got to the expected one in time
    bool waitForConnectionCount( size_t expected, std::chrono::milliseconds timeout ) {
        const auto deadline = steady_clock::now() + timeout;
        while ( connectionCount() != expected ) {
            if ( steady_clock::now() >= deadline )
                return false;
            std::this_thread::sleep_for( 10ms );
        }
        return true;
    }
};

void LimitsTestPeer::onMessage( const std::string& msg, skutils::ws::opcv /*eOpCode*/ ) {
    sendMessage( msg );
}

class RawWsClient {
    int fd_ = -1;

    int msecondsLeft( steady_clock::time_point deadline ) const {
        return int( std::chrono::duration_cast< std::chrono::milliseconds >(
            deadline - steady_clock::now() )
                        .count() );
    }
    bool waitReadable( steady_clock::time_point deadline ) const {
        for ( ;; ) {
            const int msLeft = msecondsLeft( deadline );
            if ( msLeft <= 0 )
                return false;
            pollfd pfd{ fd_, POLLIN, 0 };
            const int n = ::poll( &pfd, 1, msLeft );
            if ( n > 0 )
                return true;
            if ( n == 0 || errno != EINTR )
                return false;
        }
    }
    bool readExact( char* p, size_t cnt, steady_clock::time_point deadline ) {
        while ( cnt > 0 ) {
            if ( !waitReadable( deadline ) )
                return false;
            const ssize_t n = ::recv( fd_, p, cnt, 0 );
            if ( n < 0 && errno == EINTR )
                continue;
            if ( n <= 0 )
                return false;
            p += n;
            cnt -= size_t( n );
        }
        return true;
    }

public:
    explicit RawWsClient( int port, int receiveBufferSize = 0 ) {
        fd_ = ::socket( AF_INET, SOCK_STREAM, 0 );
        BOOST_REQUIRE( fd_ >= 0 );
        if ( receiveBufferSize > 0 )
            ::setsockopt(
                fd_, SOL_SOCKET, SO_RCVBUF, &receiveBufferSize, sizeof( receiveBufferSize ) );
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons( uint16_t( port ) );
        sa.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
        BOOST_REQUIRE( ::connect( fd_, reinterpret_cast< sockaddr* >( &sa ), sizeof( sa ) ) == 0 );
        BOOST_REQUIRE( sendAll( "GET / HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string( port ) +
                                "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                "Sec-WebSocket-Version: 13\r\n\r\n" ) );
        std::string answer;
        const auto deadline = steady_clock::now() + 10s;
        while ( answer.find( "\r\n\r\n" ) == std::string::npos ) {
            char c;
            // one byte at a time, not to take frames that may follow the answer
            BOOST_REQUIRE( readExact( &c, 1, deadline ) );
            answer += c;
        }
        BOOST_REQUIRE_MESSAGE( answer.find( " 101 " ) != std::string::npos, answer );
    }
    ~RawWsClient() {
        if ( fd_ >= 0 )
            ::close( fd_ );
    }

    bool sendAll( const std::string& data ) {
        size_t cntSent = 0;
        while ( cntSent < data.size() ) {
            const ssize_t n =
                ::send( fd_, data.data() + cntSent, data.size() - cntSent, MSG_NOSIGNAL );
            if ( n < 0 && errno == EINTR )
                continue;
            if ( n <= 0 )
                return false;
            cntSent += size_t( n );
        }
        return true;
    }

    // sends one masked frame, opcode and FIN as in RFC 6455
    bool sendFrame( uint8_t opcode, bool isFinal, const std::string& payload ) {
        std::string frame;
        frame += char( ( isFinal ? 0x80 : 0x00 ) | opcode );
        const uint64_t cnt = payload.size();
        if ( cnt < 126 )
            frame += char( 0x80 | cnt );
        else if ( cnt <= 0xFFFF ) {
            frame += char( 0x80 | 126 );
            frame += char( ( cnt >> 8 ) & 0xFF );
            frame += char( cnt & 0xFF );
        } else {
            frame += char( 0x80 | 127 );
            for ( int i = 7; i >= 0; --i )
                frame += char( ( cnt >> ( 8 * i ) ) & 0xFF );
        }
        frame.append( 4, '\0' );  // a zero masking key leaves the payload as it is
        frame += payload;
        return sendAll( frame );
    }
    bool sendText( const std::string& payload ) { return sendFrame( 0x1, true, payload ); }

    // reads one whole data message, which the server may send as several frames
    bool readMessage( std::string& message, std::chrono::milliseconds timeout = 10s ) {
        const auto deadline = steady_clock::now() + timeout;
        message.clear();
        for ( ;; ) {
            unsigned char head[2];
            if ( !readExact( reinterpret_cast< char* >( head ), 2, deadline ) )
                return false;
            const bool isFinal = ( head[0] & 0x80 ) != 0;
            const uint8_t opcode = head[0] & 0x0F;
            uint64_t cnt = head[1] & 0x7F;
            if ( cnt >= 126 ) {
                unsigned char ext[8];
                const size_t cntExt = ( cnt == 126 ) ? 2 : 8;
                if ( !readExact( reinterpret_cast< char* >( ext ), cntExt, deadline ) )
                    return false;
                cnt = 0;
                for ( size_t i = 0; i < cntExt; ++i )
                    cnt = ( cnt << 8 ) | ext[i];
            }
            std::string payload( cnt, '\0' );
            if ( cnt > 0 && !readExact( payload.data(), cnt, deadline ) )
                return false;
            if ( opcode >= 0x8 ) {
                if ( opcode == 0x8 )
                    return false;  // closed
                continue;          // ping or pong
            }
            message += payload;
            if ( isFinal )
                return true;
        }
    }

    // waits for the server's close frame, or for the connection to end without one
    // (closeStatus -1); false if neither happened in time
    bool waitForClose( int& closeStatus, std::chrono::milliseconds timeout = 10s ) {
        const auto deadline = steady_clock::now() + timeout;
        std::string received;
        closeStatus = -1;
        for ( ;; ) {
            if ( received.size() >= 4 && uint8_t( received[0] ) == 0x88 ) {
                closeStatus = ( uint8_t( received[2] ) << 8 ) | uint8_t( received[3] );
                return true;
            }
            if ( !waitReadable( deadline ) )
                return false;
            char buf[64 * 1024];
            const ssize_t n = ::recv( fd_, buf, sizeof( buf ), 0 );
            if ( n < 0 && errno == EINTR )
                continue;
            if ( n > 0 ) {
                received.append( buf, size_t( n ) );
                continue;
            }
            return n == 0 || errno == ECONNRESET;
        }
    }
};

int testPort( int offset ) {
    return skutils::test::g_nDefaultPort + 300 + offset;
}

}  // namespace

BOOST_AUTO_TEST_SUITE( SkUtils )
BOOST_AUTO_TEST_SUITE( ws_limits )

// what was sent leaves the send queue: a peer that reads keeps its connection, however much it
// gets in total
BOOST_AUTO_TEST_CASE( reading_peer_stays_connected ) {
    WsLimitsRestorer restorer;
    restorer.bns.max_send_queue_size_ = 64 * 1024;
    LimitsTestServer server( testPort( 0 ) );
    RawWsClient client( testPort( 0 ) );

    // bigger than one write portion, so a message leaves the queue in several parts
    const size_t cntMessages = 40, messageSize = 40 * 1024;
    for ( size_t i = 0; i < cntMessages; ++i ) {
        const std::string message( messageSize, char( 'a' + i % 26 ) );
        BOOST_REQUIRE( client.sendText( message ) );
        std::string echo;
        BOOST_REQUIRE_MESSAGE( client.readMessage( echo ), "no answer to message " << i );
        BOOST_REQUIRE( echo == message );
    }
    BOOST_REQUIRE_EQUAL( server.connectionCount(), 1 );
}

// Subscription notifications come from threads other than the service one, whether the peer
// reads or not
BOOST_AUTO_TEST_CASE( subscriber_that_stops_reading_is_disconnected ) {
    WsLimitsRestorer restorer;
    restorer.bns.max_send_queue_size_ = 1024 * 1024;
    LimitsTestServer server( testPort( 1 ) );
    RawWsClient client( testPort( 1 ), 4096 );
    BOOST_REQUIRE( server.waitForConnectionCount( 1, 5s ) );
    const skutils::ws::hdl_t hdl = server.firstConnection();
    const std::string notification( 256 * 1024, 'n' );

    // fill the socket first, so it never gets writable again: the usual moment for a close
    bool isSocketFull = false;
    for ( size_t i = 0; i < 64 && !isSocketFull; ++i ) {
        BOOST_REQUIRE( server.sendMessage( hdl, notification ) );
        const auto deadline = steady_clock::now() + 1s;
        while ( server.queuedBytes() > 0 && steady_clock::now() < deadline )
            std::this_thread::sleep_for( 5ms );
        isSocketFull = server.queuedBytes() > 0;
    }
    BOOST_REQUIRE_MESSAGE( isSocketFull, "the socket did not fill up" );
    BOOST_REQUIRE_EQUAL( server.connectionCount(), 1 );

    // then overflow the queue
    bool isRefused = false;
    for ( size_t i = 0; i < 16 && !isRefused; ++i )
        isRefused = !server.sendMessage( hdl, notification );
    BOOST_REQUIRE_MESSAGE( isRefused, "the send queue took more than its limit" );

    BOOST_REQUIRE_MESSAGE( server.waitForConnectionCount( 0, 10s ),
        "the peer that does not read is still connected" );
}

BOOST_AUTO_TEST_CASE( message_size_is_limited ) {
    WsLimitsRestorer restorer;
    const size_t maxMessageSize = 64 * 1024;
    restorer.bns.max_message_size_ = maxMessageSize;
    LimitsTestServer server( testPort( 2 ) );

    {  // the largest allowed message
        RawWsClient client( testPort( 2 ) );
        const std::string message( maxMessageSize, 'm' );
        BOOST_REQUIRE( client.sendText( message ) );
        std::string echo;
        BOOST_REQUIRE( client.readMessage( echo ) );
        BOOST_REQUIRE( echo == message );
    }

    {  // one byte more
        RawWsClient client( testPort( 2 ) );
        client.sendText( std::string( maxMessageSize + 1, 'm' ) );
        int closeStatus = 0;
        BOOST_REQUIRE( client.waitForClose( closeStatus ) );
        BOOST_REQUIRE_EQUAL( closeStatus, 1009 );  // message too big
    }

    {  // fragments are counted together
        RawWsClient client( testPort( 2 ) );
        client.sendFrame( 0x1, false, std::string( 40 * 1024, 'f' ) );
        client.sendFrame( 0x0, true, std::string( 40 * 1024, 'f' ) );
        int closeStatus = 0;
        BOOST_REQUIRE( client.waitForClose( closeStatus ) );
        BOOST_REQUIRE_EQUAL( closeStatus, 1009 );
    }

    BOOST_REQUIRE( server.waitForConnectionCount( 0, 10s ) );
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
