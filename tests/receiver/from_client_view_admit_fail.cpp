// Must not compile: a client uplink receiver never views unchecked data.
#include "../../xbuffer_receiver.hpp"
using namespace xbuffer;

struct ClientViewRoot { std::uint32_t x{}; };
XBUFFER_RECORD_DERIVED(ClientViewRoot, (), x)
XBUFFER_REGISTER_SCHEMA_NAME(ClientViewRoot, "test.ClientViewRoot")

int main() {
    XReceiver<XLink::from_client> rx(XUntypedBuffer::maximum_capacity(4096));
    std::string wire;
    return rx.view<ClientViewRoot, XCheck::admit>(wire) ? 0 : 1;
}
