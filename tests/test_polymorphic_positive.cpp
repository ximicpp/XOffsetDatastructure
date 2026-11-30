// Configure-time positive control for the negative test beside this file.
// Keep its dependency surface and public API call aligned with that test.
#include "xbuffer.hpp"

struct NonPolymorphicRoot {
    int value = 7;
};
XBUFFER_RECORD_DERIVED(NonPolymorphicRoot, (), value)

int main() {
    xbuffer::XUntypedBuffer buffer;
    return buffer.make<NonPolymorphicRoot>()->value == 7 ? 0 : 1;
}
