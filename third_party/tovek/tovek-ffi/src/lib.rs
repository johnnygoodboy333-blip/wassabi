use std::panic::{catch_unwind, AssertUnwindSafe};
use std::slice;
use std::sync::Once;

static INIT: Once = Once::new();

fn ensure_init() {
    INIT.call_once(|| {
        luau_lifter::install_quiet_panic_hook();
        let _ = luau_lifter::configure_thread_pool(2);
    });
}

unsafe fn alloc_bytes(bytes: Vec<u8>, out_len: *mut usize) -> *mut u8 {
    let mut boxed = bytes.into_boxed_slice();
    let len = boxed.len();
    let ptr = boxed.as_mut_ptr();
    std::mem::forget(boxed);
    if !out_len.is_null() {
        unsafe { *out_len = len };
    }
    ptr
}

fn set_result(text: String, status: i32, out_len: *mut usize, out_status: *mut i32) -> *mut u8 {
    if !out_status.is_null() {
        unsafe { *out_status = status };
    }
    unsafe { alloc_bytes(text.into_bytes(), out_len) }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn orion_tovek_decompile(
    bytecode: *const u8,
    bytecode_len: usize,
    encode_key: u8,
    script_name: *const u8,
    script_name_len: usize,
    flags: *const u8,
    flags_len: usize,
    dont_reuse_var: i32,
    out_len: *mut usize,
    out_status: *mut i32,
) -> *mut u8 {
    ensure_init();
    if bytecode.is_null() || bytecode_len == 0 {
        return set_result("deserialize: empty bytecode".to_string(), 400, out_len, out_status);
    }
    let bytes = unsafe { slice::from_raw_parts(bytecode, bytecode_len) }.to_vec();
    let script = if script_name.is_null() || script_name_len == 0 {
        None
    } else {
        let raw = unsafe { slice::from_raw_parts(script_name, script_name_len) };
        Some(String::from_utf8_lossy(raw).into_owned())
    };
    let flags_text = if flags.is_null() || flags_len == 0 {
        None
    } else {
        let raw = unsafe { slice::from_raw_parts(flags, flags_len) };
        Some(String::from_utf8_lossy(raw).into_owned())
    };
    let dont_reuse = dont_reuse_var != 0;

    let result = catch_unwind(AssertUnwindSafe(move || {
        let mut settings = luau_lifter::EngineOptions::default();
        if let Some(text) = flags_text {
            let trimmed = text.trim();
            if !trimmed.is_empty() {
                settings = match trimmed.parse::<luau_lifter::EngineOptions>() {
                    Ok(parsed) => parsed,
                    Err(error) => return (400, format!("invalid x-decompile-flags: {error}")),
                };
            }
        }
        if dont_reuse {
            settings = settings.with_dont_reuse_var(true);
        }
        let script_owned = script;
        let bytes_owned = bytes;
        match luau_lifter::with_decompile_stack(move || {
            luau_lifter::try_decompile_bytecode_with_settings(
                &bytes_owned,
                encode_key,
                script_owned.as_deref(),
                settings,
            )
        }) {
            Ok(source) => (200, source),
            Err(error) => (400, error),
        }
    }));

    match result {
        Ok((status, text)) => set_result(text, status, out_len, out_status),
        Err(payload) => {
            let message = payload
                .downcast_ref::<String>()
                .cloned()
                .or_else(|| payload.downcast_ref::<&str>().map(|s| (*s).to_string()))
                .unwrap_or_else(|| "panic while decompiling bytecode".to_string());
            set_result(format!("panicked: {message}"), 500, out_len, out_status)
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn orion_tovek_free(ptr: *mut u8, len: usize) {
    if !ptr.is_null() {
        let _ = unsafe { Vec::from_raw_parts(ptr, len, len) };
    }
}
