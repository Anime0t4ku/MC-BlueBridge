#include "bluebridge_state.h"
#include "bluebridge_platform.h"
#include "usb_device.h"
#include "led_status.h"
#include "pico/cyw43_arch.h"
#include "pico/multicore.h"
#include "pico/flash.h"
#include "btstack_run_loop.h"

int main(void) {
    bb_state_init();
    flash_safe_execute_core_init();
#if BB_LITE
    // RP2040 scratch banks are only 4 KB each. CDC operations need a larger
    // core-1 stack, explicitly reserved in main SRAM instead of scratch RAM.
    static uint32_t usb_stack[6144] __attribute__((aligned(8)));
    multicore_launch_core1_with_stack(bb_usb_core1, usb_stack, sizeof(usb_stack));
#else
    multicore_launch_core1(bb_usb_core1);
#endif
    if (cyw43_arch_init()) return 1;
    bb_led_init();
    bb_platform_init();
    btstack_run_loop_execute();
    return 0;
}
