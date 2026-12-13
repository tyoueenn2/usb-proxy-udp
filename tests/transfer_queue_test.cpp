#include "mixer_test_stubs.h"
#include <cassert>
#include <cstring>
#include <iostream>

int main() {
    TransferQueue<usb_raw_transfer_io> queue;
    unsigned sent = 0, received = 0;
    auto report = [](unsigned id) {
        usb_raw_transfer_io item{};
        constexpr unsigned lengths[] = {4096, 7, 0, 64, 1, 4095};
        item.inner.length = lengths[id % 6];
        item.inner.flags = id % 2;
        item.inner.ep = id % 16;
        std::memset(item.data, int(id & 255), item.inner.length);
        item.injection_deadline_ns = id + 17;
        item.mouse_generation = id + 18;
        item.click_session = id * 37;
        item.physical_x = -int(id);
        item.synthetic_apply_buttons = id % 3;
        return item;
    };
    auto push = [&](unsigned count) {
        while (count--) {
            auto input = report(sent++);
            queue.push_back(input);
            assert(queue.size() == sent - received);
        }
    };
    auto pop = [&](unsigned count) {
        while (count--) {
            assert(!queue.empty());
            auto expected = report(received++);
            assert(queue.front().mouse_generation == expected.mouse_generation);
            usb_raw_transfer_io item{};
            queue.pop_into(item);
            assert(item.inner.length == expected.inner.length);
            assert(item.inner.flags == expected.inner.flags && item.inner.ep == expected.inner.ep);
            assert(!std::memcmp(item.data, expected.data, item.inner.length));
            assert(item.injection_deadline_ns == expected.injection_deadline_ns);
            assert(item.mouse_generation == expected.mouse_generation);
            assert(item.click_session == expected.click_session);
            assert(item.physical_x == expected.physical_x);
            assert(item.synthetic_apply_buttons == expected.synthetic_apply_buttons);
            assert(queue.size() == sent - received);
        }
    };
    for (int repeat = 0; repeat < 20; ++repeat) {
        push(32);
        pop(23);
        push(23); // Wrap the tail without draining.
        push(9);  // OUT transfers can exceed the IN queue limit.
        pop(17);
        push(4);  // Must remain behind overflow entries.
        pop(28);
        assert(queue.empty());
        push(1);
        pop(1);
    }
    std::cout << "FIFO, wrap, overflow, reuse, payload and metadata checks passed\n";
}
