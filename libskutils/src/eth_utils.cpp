
#include <skutils/eth_utils.h>
#include <algorithm>

namespace skutils {

namespace eth {

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// Value of the 32-byte ABI word at pos, only its last 4 bytes count
static uint32_t abi_word_2_uint32( const vec_bytes& b, size_t pos ) {
    uint32_t n = 0;
    for ( size_t i = pos + 28; i < pos + 32; ++i )
        n = ( n << 8 ) | b[i];
    return n;
}

std::string call_error_message_2_str( const vec_bytes& b ) {
    // see https://solidity.readthedocs.io/en/v0.5.6/control-structures.html?highlight=require
    if ( b.size() <= 4 + 32 + 32 || b[0] != 0x08 || b[1] != 0xc3 || b[2] != 0x79 || b[3] != 0xa0 )
        return std::string( "" );
    // a contract can claim any offset and length. The text becomes part of the block hash, so
    // every node must get the same one from the same bytes.
    const size_t offset = std::min< size_t >( 4 + 32 + abi_word_2_uint32( b, 4 ), b.size() );
    const size_t length = std::min< size_t >( abi_word_2_uint32( b, 4 + 32 ), b.size() - offset );
    const auto begin = b.begin() + offset;
    return std::string( begin, std::find( begin, begin + length, 0 ) );
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

};  // namespace eth


};  // namespace skutils
