#if ( !defined __SKUTILS_JSON_LIMITS_H )
#define __SKUTILS_JSON_LIMITS_H 1

#include <stddef.h>
#include <string_view>

namespace skutils {
namespace json_limits {

/// JSON libraries on the request path copy and serialize documents recursively
constexpr size_t MAX_NESTING_DEPTH = 64;

/// Fits a hex-encoded transaction of the largest size consensus carries (8 MiB per proposal)
constexpr size_t DEFAULT_MAX_REQUEST_SIZE = 32 * 1000 * 1000;

/// String contents are skipped; the text is not validated, malformed JSON is left to the parser
inline bool nesting_depth_exceeds(
    std::string_view json, size_t maxDepth = MAX_NESTING_DEPTH ) noexcept {
    size_t depth = 0;
    bool inString = false, isEscaped = false;
    for ( const char c : json ) {
        if ( inString ) {
            if ( isEscaped )
                isEscaped = false;
            else if ( c == '\\' )
                isEscaped = true;
            else if ( c == '"' )
                inString = false;
            continue;
        }
        switch ( c ) {
        case '"':
            inString = true;
            break;
        case '[':
        case '{':
            if ( ++depth > maxDepth )
                return true;
            break;
        case ']':
        case '}':
            if ( depth > 0 )
                --depth;
            break;
        default:
            break;
        }
    }
    return false;
}

};  // namespace json_limits
};  // namespace skutils

#endif  /// (!defined __SKUTILS_JSON_LIMITS_H)
