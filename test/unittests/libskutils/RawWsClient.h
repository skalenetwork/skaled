#pragma once

#include <boost/test/unit_test.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <string>

namespace skutils {
namespace test {

// A WebSocket client on a plain socket: it sends any bytes, and none of its waits is endless
class RawWsClient {
    using steady_clock = std::chrono::steady_clock;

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
        const auto deadline = steady_clock::now() + std::chrono::seconds( 10 );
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
    bool readMessage(
        std::string& message, std::chrono::milliseconds timeout = std::chrono::seconds( 10 ) ) {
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
    bool waitForClose(
        int& closeStatus, std::chrono::milliseconds timeout = std::chrono::seconds( 10 ) ) {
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

}  // namespace test
}  // namespace skutils
