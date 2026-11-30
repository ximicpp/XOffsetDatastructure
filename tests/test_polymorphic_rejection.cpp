// This must fail at XUntypedBuffer::make<T>'s byte-copy-safety static assertion.
#include "xbuffer.hpp"

struct PolymorphicRoot {
    int value = 7;
    virtual ~PolymorphicRoot() = default;
};

int main() {
    xbuffer::XUntypedBuffer buffer;
    return buffer.make<PolymorphicRoot>()->value == 7 ? 0 : 1;
}
