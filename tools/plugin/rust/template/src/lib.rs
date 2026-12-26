#![no_std]

mod cafe;

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    core::arch::wasm32::unreachable()
}

fn log(text: &str) {
    unsafe { cafe::log(cafe::CAFE_LOG_INFO, text.as_ptr(), text.len() as u32) };
}

#[no_mangle]
pub extern "C" fn cafe_plugin_init() -> i32 {
    log("rustdemo loaded");
    cafe::CAFE_OK
}

#[no_mangle]
pub extern "C" fn cafe_plugin_shutdown() -> i32 {
    cafe::CAFE_OK
}
