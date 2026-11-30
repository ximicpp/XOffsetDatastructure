#ifndef XBUFFER_SIGNATURE_TYPE_NAMES_HPP
#define XBUFFER_SIGNATURE_TYPE_NAMES_HPP

#include "signature_type_list.hpp"

#include <string>
#include <vector>

namespace xbuffer::signature {

inline std::vector<std::string> exported_type_names() {
    std::vector<std::string> names;
    #define XBUFFER_PUSH_NAME(Type, Name) \
        names.emplace_back(Name);
    XBUFFER_SIGNATURE_TYPE_LIST(XBUFFER_PUSH_NAME)
    #undef XBUFFER_PUSH_NAME
    return names;
}

} // namespace xbuffer::signature

#endif // XBUFFER_SIGNATURE_TYPE_NAMES_HPP
