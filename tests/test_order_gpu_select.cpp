// ORDER1886_GPU_UUID: what is accepted, and which device it names.
#include <array>
#include <cassert>
#include <cstdio>
#include "order_gpu_select.h"

int main() {
    const auto uuid = OrderGpu::ParseUuid("00112233445566778899aabbccDDEEff");
    assert(uuid && (*uuid)[0] == 0x00 && (*uuid)[1] == 0x11 && (*uuid)[10] == 0xaa &&
           (*uuid)[15] == 0xff);
    for (const char* bad : {"", "0011", "00112233445566778899aabbccddeeff00",
                            "00112233-4455-6677-8899-aabbccddeeff",
                            "g0112233445566778899aabbccddeeff", "0x112233445566778899aabbccddeeff"}) {
        assert(!OrderGpu::ParseUuid(bad));
    }
    const std::array<OrderGpu::Uuid, 2> devices{OrderGpu::Uuid{1}, *uuid};
    assert(OrderGpu::Find(devices, *uuid) == 1);
    assert(OrderGpu::Find(devices, OrderGpu::Uuid{1}) == 0);
    assert(OrderGpu::Find(devices, OrderGpu::Uuid{2}) == -1);
    assert(OrderGpu::Find({}, *uuid) == -1);
    std::puts("GPU selection by UUID: parsing and matching passed");
}
