// Must not compile: a client uplink receiver never admits unchecked data.
#include "../../xbuffer_receiver.hpp"
using namespace xbuffer;

struct ClientRoot { std::uint32_t x{}; };
XBUFFER_RECORD_DERIVED(ClientRoot, (), x)

int main() {
    XReceiver<XLink::from_client> rx(XUntypedBuffer::maximum_capacity(4096));
    auto dst = XUntypedBuffer::create<ClientRoot>(4096, XUntypedBuffer::maximum_capacity(4096));
    std::string wire;
    return rx.reload<ClientRoot, XCheck::admit>(dst, wire) ? 0 : 1;
}
