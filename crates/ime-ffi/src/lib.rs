// SPDX-License-Identifier: GPL-3.0-or-later
//! Versioned C ABI. Pointer validity, exclusivity and lifetime are caller contracts.
#![deny(unsafe_op_in_unsafe_fn)]
#![allow(clippy::missing_safety_doc)] // The complete caller contract is in include/chengyin_ime.h.

use chengyin_core::{
    demo_dictionary, DeviceId, Dictionary, Key, Modifiers, Profile, Session, SyncState,
    MAX_DICTIONARY_BYTES, MAX_PROFILE_BYTES, MAX_SYNC_BYTES,
};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::sync::Arc;

pub struct ChengyinDictionary(Arc<Dictionary>);
pub struct ChengyinSession(Session);
pub struct ChengyinProfile(Arc<Profile>);

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_profile(
    session: *const ChengyinSession,
) -> *mut ChengyinProfile {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: caller retains the session and serializes all access.
        unsafe { session.as_ref() }.map_or(ptr::null_mut(), |s| {
            Box::into_raw(Box::new(ChengyinProfile(s.0.profile())))
        })
    }))
    .unwrap_or(ptr::null_mut())
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_new(
    data: *const u8,
    length: usize,
) -> *mut ChengyinProfile {
    if length > MAX_PROFILE_BYTES || (length > 0 && data.is_null()) {
        return ptr::null_mut();
    }
    catch_unwind(|| {
        let profile = if length == 0 {
            Some(Profile::default())
        } else {
            // SAFETY: caller provides initialized readable bytes for length.
            Profile::from_binary(unsafe { std::slice::from_raw_parts(data, length) })
        };
        profile.map_or(ptr::null_mut(), |p| {
            Box::into_raw(Box::new(ChengyinProfile(Arc::new(p))))
        })
    })
    .unwrap_or(ptr::null_mut())
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_free(profile: *mut ChengyinProfile) {
    if !profile.is_null() {
        // SAFETY: caller transfers a live uniquely owned handle, once.
        drop(unsafe { Box::from_raw(profile) });
    }
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_record(
    profile: *mut ChengyinProfile,
    key: *const u8,
    key_len: usize,
    text: *const u8,
    text_len: usize,
) -> i32 {
    guard(|| {
        if profile.is_null() || key.is_null() || text.is_null() || key_len > 63 || text_len > 256 {
            return INVALID;
        }
        // SAFETY: caller provides exclusive profile and readable bounded strings.
        let (profile, key, text) = unsafe {
            (
                &mut *profile,
                std::slice::from_raw_parts(key, key_len),
                std::slice::from_raw_parts(text, text_len),
            )
        };
        let (Ok(key), Ok(text)) = (std::str::from_utf8(key), std::str::from_utf8(text)) else {
            return INVALID;
        };
        if Arc::make_mut(&mut profile.0).record(key, text) {
            0
        } else {
            INVALID
        }
    })
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_record_selection(
    profile: *mut ChengyinProfile,
    key: *const u8,
    key_len: usize,
    text: *const u8,
    text_len: usize,
    flags: u32,
) -> i32 {
    guard(|| {
        if profile.is_null()
            || key.is_null()
            || text.is_null()
            || key_len > 63
            || text_len > 256
            || flags & !chengyin_core::fuzzy::OPTIONS_MASK != 0
        {
            return INVALID;
        }
        // SAFETY: caller grants exclusive profile access and bounded readable strings.
        let (profile, key, text) = unsafe {
            (
                &mut *profile,
                std::slice::from_raw_parts(key, key_len),
                std::slice::from_raw_parts(text, text_len),
            )
        };
        let (Ok(key), Ok(text)) = (std::str::from_utf8(key), std::str::from_utf8(text)) else {
            return INVALID;
        };
        if Arc::make_mut(&mut profile.0).record_selection(key, text, flags) {
            0
        } else {
            INVALID
        }
    })
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_count(profile: *const ChengyinProfile) -> i32 {
    guard(|| unsafe { profile.as_ref() }.map_or(INVALID, |p| p.0.entry_count() as i32))
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_binary(
    profile: *const ChengyinProfile,
    output: *mut u8,
    capacity: usize,
) -> i32 {
    guard(|| {
        // SAFETY: externally retained immutable profile.
        let Some(profile) = (unsafe { profile.as_ref() }) else {
            return INVALID;
        };
        let bytes = profile.0.to_binary();
        if !output.is_null() && capacity >= bytes.len() {
            // SAFETY: caller supplies nonoverlapping writable capacity bytes.
            unsafe {
                ptr::copy_nonoverlapping(bytes.as_ptr(), output, bytes.len());
            }
        }
        bytes.len() as i32
    })
}
/// An owned sync handle: a device identity, its clear mark and the attribution that explains a
/// profile's counts. ABI v1 additive; only appended, never changes an existing export.
pub struct ChengyinSync(SyncState);

/// Copies 16 identity bytes into an owned handle. Refuses the degenerate identities a
/// zero-filled or copied file yields, because those cannot tell two devices apart.
#[no_mangle]
pub unsafe extern "C" fn chengyin_sync_new(device: *const u8) -> *mut ChengyinSync {
    catch_unwind(|| {
        if device.is_null() {
            return ptr::null_mut();
        }
        // SAFETY: caller supplies 16 readable identity bytes.
        let mut id = [0u8; 16];
        unsafe { ptr::copy_nonoverlapping(device, id.as_mut_ptr(), 16) };
        let device = DeviceId::from_bytes(id);
        if !device.is_usable() {
            return ptr::null_mut();
        }
        Box::into_raw(Box::new(ChengyinSync(SyncState::new(device))))
    })
    .unwrap_or(ptr::null_mut())
}

/// Reads 16 identity bytes out of a live handle. Returns 0, or INVALID for NULL.
#[no_mangle]
pub unsafe extern "C" fn chengyin_sync_device(sync: *const ChengyinSync, output: *mut u8) -> i32 {
    guard(|| {
        // SAFETY: live handle and 16 writable identity bytes, or null output.
        let Some(sync) = (unsafe { sync.as_ref() }) else {
            return INVALID;
        };
        if !output.is_null() {
            // SAFETY: caller supplies 16 writable, nonoverlapping bytes.
            unsafe {
                ptr::copy_nonoverlapping(sync.0.device().as_bytes().as_ptr(), output, 16);
            }
        }
        0
    })
}

/// Exports a profile's learned state as a merge envelope. Required bytes, no NUL; NULL or a
/// short output writes nothing. Allocates; run it outside the input thread.
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_export_sync(
    profile: *const ChengyinProfile,
    sync: *const ChengyinSync,
    output: *mut u8,
    capacity: usize,
) -> i32 {
    guard(|| {
        // SAFETY: live immutable profile and sync handle.
        let (Some(profile), Some(sync)) = (unsafe { profile.as_ref() }, unsafe { sync.as_ref() })
        else {
            return INVALID;
        };
        let bytes = profile.0.export_sync(&sync.0).encode();
        if bytes.len() > MAX_SYNC_BYTES {
            return INVALID;
        }
        if !output.is_null() && capacity >= bytes.len() {
            // SAFETY: caller supplies nonoverlapping writable capacity bytes.
            unsafe {
                ptr::copy_nonoverlapping(bytes.as_ptr(), output, bytes.len());
            }
        }
        bytes.len() as i32
    })
}

/// Folds a peer envelope into a profile and its sync state in place. Returns the number of
/// added rows plus INVALID's complement on a refusal, so a caller can tell "nothing new" from
/// "rejected": >= 0 means merged, INVALID means the bytes were refused and nothing changed.
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_merge_sync(
    profile: *mut ChengyinProfile,
    sync: *mut ChengyinSync,
    data: *const u8,
    length: usize,
) -> i32 {
    guard(|| {
        if profile.is_null() || sync.is_null() || data.is_null() || length > MAX_SYNC_BYTES {
            return INVALID;
        }
        // SAFETY: caller grants exclusive access to both handles and readable bounded bytes.
        let (profile, sync, bytes) = unsafe {
            (
                &mut *profile,
                &mut *sync,
                std::slice::from_raw_parts(data, length),
            )
        };
        let Ok(peer) = chengyin_core::SyncExport::decode(bytes) else {
            return INVALID;
        };
        // The profile is behind an Arc so a session can hold a snapshot; a merge needs to
        // mutate it, which the exclusive handle above makes safe.
        let merged = sync.0.merge(Arc::make_mut(&mut profile.0), &peer);
        match merged {
            Ok(outcome) => (outcome.added + outcome.updated) as i32,
            Err(_) => INVALID,
        }
    })
}

/// Serializes the sync metadata so a worker can persist it beside the profile. Required
/// bytes, no NUL; NULL or a short output writes nothing.
#[no_mangle]
pub unsafe extern "C" fn chengyin_sync_binary(
    sync: *const ChengyinSync,
    output: *mut u8,
    capacity: usize,
) -> i32 {
    guard(|| {
        // SAFETY: live immutable handle.
        let Some(sync) = (unsafe { sync.as_ref() }) else {
            return INVALID;
        };
        let bytes = sync.0.encode();
        if !output.is_null() && capacity >= bytes.len() {
            // SAFETY: caller supplies nonoverlapping writable capacity bytes.
            unsafe {
                ptr::copy_nonoverlapping(bytes.as_ptr(), output, bytes.len());
            }
        }
        bytes.len() as i32
    })
}

/// Rebuilds a sync handle from metadata previously written by `chengyin_sync_binary`. NULL
/// for anything this build cannot prove it understands; the caller then keeps the handle it
/// had and merely loses the deduplication of the next merge.
#[no_mangle]
pub unsafe extern "C" fn chengyin_sync_new_binary(
    data: *const u8,
    length: usize,
) -> *mut ChengyinSync {
    if length > MAX_SYNC_BYTES || data.is_null() {
        return ptr::null_mut();
    }
    catch_unwind(|| {
        // SAFETY: caller provides initialized readable bytes for length.
        let bytes = unsafe { std::slice::from_raw_parts(data, length) };
        SyncState::decode(bytes).map_or(ptr::null_mut(), |state| {
            Box::into_raw(Box::new(ChengyinSync(state)))
        })
    })
    .unwrap_or(ptr::null_mut())
}

/// Clear only the local profile, assigning future confirmations to a fresh source.
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_reset_local_source(
    profile: *mut ChengyinProfile,
    sync: *mut ChengyinSync,
    device: *const u8,
) -> i32 {
    guard(|| {
        // SAFETY: callers provide two exclusive live handles and 16 readable ID bytes.
        let (Some(profile), Some(sync)) = (unsafe { profile.as_mut() }, unsafe { sync.as_mut() })
        else {
            return INVALID;
        };
        if device.is_null() {
            return INVALID;
        }
        let mut id = [0u8; 16];
        unsafe { ptr::copy_nonoverlapping(device, id.as_mut_ptr(), id.len()) };
        match sync
            .0
            .reset_local_source(Arc::make_mut(&mut profile.0), DeviceId::from_bytes(id))
        {
            Ok(()) => 0,
            Err(_) => INVALID,
        }
    })
}

/// Empties a profile and replaces its attribution with a clear boundary. Run it on the settings
/// thread: it allocates and must not interleave with an input context's own mutation.
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_clear_sync(
    profile: *mut ChengyinProfile,
    sync: *mut ChengyinSync,
) -> i32 {
    guard(|| {
        if profile.is_null() || sync.is_null() {
            return INVALID;
        }
        // SAFETY: caller grants exclusive access to both handles.
        let (profile, sync) = unsafe { (&mut *profile, &mut *sync) };
        sync.0.clear(Arc::make_mut(&mut profile.0));
        0
    })
}

/// Empties a profile and makes the same clear cover `length` bytes of an envelope the remote
/// already publishes. The desktop uses this instead of the plain clear when it can read the
/// remote at the moment of clearing, so one clear reaches records this device never downloaded.
///
/// The bytes are a whole `MSWYSYN1` envelope, exactly what `chengyin_profile_export_sync`
/// produced on the peer: a caller does not build rows by hand, it passes the file it fetched.
/// A refusal (corrupt bytes, wrong format) returns CHENGYIN_INVALID and changes nothing.
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_clear_covering_sync(
    profile: *mut ChengyinProfile,
    sync: *mut ChengyinSync,
    data: *const u8,
    length: usize,
) -> i32 {
    guard(|| {
        if profile.is_null() || sync.is_null() || (length > 0 && data.is_null()) {
            return INVALID;
        }
        // SAFETY: caller grants exclusive access to both handles and readable bounded bytes.
        let (profile, sync) = unsafe { (&mut *profile, &mut *sync) };
        let rows = if length == 0 {
            Vec::new()
        } else {
            // SAFETY: caller provides initialized readable bytes for length.
            let bytes = unsafe { std::slice::from_raw_parts(data, length) };
            let Ok(peer) = chengyin_core::SyncExport::decode(bytes) else {
                return INVALID;
            };
            peer.rows
        };
        sync.0.clear_covering(Arc::make_mut(&mut profile.0), &rows);
        0
    })
}

/// Completes a clear that is still pending by widening it over `length` bytes of a remote
/// envelope read after the clear happened. Returns 0, or CHENGYIN_INVALID.
///
/// This is the reconnect half of the contract: a device that cleared while offline calls this
/// once it can read the remote again, so a clear issued before the remote content was visible
/// still reaches it. It only ever widens the boundary, so a transport may retry it freely after
/// a lost acknowledgement; and it never touches this device's own contributions, which is what
/// preserves a word learned *after* the clear. A no-op when no clear has happened.
#[no_mangle]
pub unsafe extern "C" fn chengyin_profile_complete_clear_sync(
    profile: *mut ChengyinProfile,
    sync: *mut ChengyinSync,
    data: *const u8,
    length: usize,
) -> i32 {
    guard(|| {
        if profile.is_null() || sync.is_null() || (length > 0 && data.is_null()) {
            return INVALID;
        }
        // SAFETY: caller grants exclusive access to both handles and readable bounded bytes.
        let (profile, sync) = unsafe { (&mut *profile, &mut *sync) };
        let rows = if length == 0 {
            Vec::new()
        } else {
            // SAFETY: caller provides initialized readable bytes for length.
            let bytes = unsafe { std::slice::from_raw_parts(data, length) };
            let Ok(peer) = chengyin_core::SyncExport::decode(bytes) else {
                return INVALID;
            };
            peer.rows
        };
        sync.0.extend_clear(Arc::make_mut(&mut profile.0), &rows);
        0
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_sync_free(sync: *mut ChengyinSync) {
    if !sync.is_null() {
        // SAFETY: caller transfers a live uniquely owned handle, once.
        drop(unsafe { Box::from_raw(sync) });
    }
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_set_profile(
    session: *mut ChengyinSession,
    profile: *const ChengyinProfile,
) -> i32 {
    guard(|| {
        // SAFETY: live exclusive session and retained immutable profile.
        let (Some(session), Some(profile)) =
            (unsafe { session.as_mut() }, unsafe { profile.as_ref() })
        else {
            return INVALID;
        };
        if session.0.set_profile(Arc::clone(&profile.0)) {
            0
        } else {
            BUSY
        }
    })
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_session_configure(
    session: *mut ChengyinSession,
    page_size: u32,
    flags: u32,
) -> i32 {
    guard(|| {
        if !(1..=9).contains(&page_size) || flags & !3 != 0 {
            return INVALID;
        }
        // SAFETY: caller serializes exclusive access to the live session.
        let Some(session) = (unsafe { session.as_mut() }) else {
            return INVALID;
        };
        if session
            .0
            .configure(page_size as usize, flags & 1 != 0, flags & 2 != 0)
        {
            0
        } else {
            BUSY
        }
    })
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_session_learn_commit(session: *mut ChengyinSession) -> i32 {
    guard(|| {
        // SAFETY: live exclusive session; host has already accepted its commit.
        unsafe { session.as_mut() }.map_or(INVALID, |s| i32::from(s.0.learn_commit()))
    })
}

const INVALID: i32 = -1;
const PANIC: i32 = -2;
const BUSY: i32 = -3;

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_configure_matching(
    session: *mut ChengyinSession,
    flags: u32,
) -> i32 {
    guard(|| {
        if flags & !chengyin_core::fuzzy::OPTIONS_MASK != 0 {
            return INVALID;
        }
        // SAFETY: exclusive access to a live session, or null.
        let Some(s) = (unsafe { session.as_mut() }) else {
            return INVALID;
        };
        if s.0.configure_matching(flags) {
            0
        } else {
            BUSY
        }
    })
}

/// Enable immediate prefix commits while idle. Default is legacy staged mode.
/// # Safety
/// `session` must be null or exclusively borrowed from a live session handle.
#[no_mangle]
pub unsafe extern "C" fn chengyin_session_configure_incremental(
    session: *mut ChengyinSession,
    enabled: u32,
) -> i32 {
    guard(|| {
        if enabled > 1 {
            return INVALID;
        }
        let Some(s) = (unsafe { session.as_mut() }) else {
            return INVALID;
        };
        if s.0.configure_incremental(enabled != 0) {
            0
        } else {
            BUSY
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_candidate_marks(
    session: *const ChengyinSession,
    index: usize,
    buffer: *mut u8,
    capacity: usize,
) -> i32 {
    guard(|| {
        // SAFETY: externally serialized live session, or null.
        let Some(s) = (unsafe { session.as_ref() }) else {
            return INVALID;
        };
        let (Some(candidate), Some(marks)) = (s.0.candidate(index), s.0.candidate_marks(index))
        else {
            return INVALID;
        };
        let size = candidate.pinyin.len();
        if !buffer.is_null() && capacity >= size {
            // SAFETY: caller supplies capacity writable bytes; ASCII spelling uses byte indices.
            let output = unsafe { std::slice::from_raw_parts_mut(buffer, size) };
            for (at, value) in output.iter_mut().enumerate() {
                *value = u8::from(marks[at / 64] & (1 << (at % 64)) != 0);
            }
        }
        size as i32
    })
}

fn guard(action: impl FnOnce() -> i32) -> i32 {
    catch_unwind(AssertUnwindSafe(action)).unwrap_or(PANIC)
}

#[no_mangle]
pub extern "C" fn chengyin_ime_abi_version() -> u32 {
    1
}

#[no_mangle]
pub extern "C" fn chengyin_dictionary_new_demo() -> *mut ChengyinDictionary {
    catch_unwind(|| Box::into_raw(Box::new(ChengyinDictionary(demo_dictionary()))))
        .unwrap_or(ptr::null_mut())
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_dictionary_new_tsv(
    data: *const u8,
    length: usize,
) -> *mut ChengyinDictionary {
    if data.is_null() || length == 0 || length > MAX_DICTIONARY_BYTES {
        return ptr::null_mut();
    }
    catch_unwind(|| {
        // SAFETY: caller provides a readable, initialized region of length bytes.
        let bytes = unsafe { std::slice::from_raw_parts(data, length) };
        let dictionary = std::str::from_utf8(bytes)
            .ok()
            .and_then(|s| Dictionary::from_tsv(s).ok());
        dictionary.map_or(ptr::null_mut(), |d| {
            Box::into_raw(Box::new(ChengyinDictionary(Arc::new(d))))
        })
    })
    .unwrap_or(ptr::null_mut())
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_dictionary_new_binary(
    data: *const u8,
    length: usize,
) -> *mut ChengyinDictionary {
    if data.is_null() || length == 0 || length > MAX_DICTIONARY_BYTES {
        return ptr::null_mut();
    }
    catch_unwind(|| {
        // SAFETY: caller supplies initialized readable bytes for this length.
        let bytes = unsafe { std::slice::from_raw_parts(data, length) };
        Dictionary::from_binary(bytes)
            .ok()
            .map_or(ptr::null_mut(), |d| {
                Box::into_raw(Box::new(ChengyinDictionary(Arc::new(d))))
            })
    })
    .unwrap_or(ptr::null_mut())
}

/// Settings/CLI path only: bounded auto-detection and complete validation.
#[no_mangle]
pub unsafe extern "C" fn chengyin_dictionary_new_import(
    data: *const u8,
    length: usize,
) -> *mut ChengyinDictionary {
    if data.is_null() || length == 0 || length > MAX_DICTIONARY_BYTES {
        return ptr::null_mut();
    }
    catch_unwind(|| {
        // SAFETY: caller supplies a readable initialized byte buffer of length.
        let bytes = unsafe { std::slice::from_raw_parts(data, length) };
        Dictionary::import(bytes).ok().map_or(ptr::null_mut(), |d| {
            Box::into_raw(Box::new(ChengyinDictionary(Arc::new(d))))
        })
    })
    .unwrap_or(ptr::null_mut())
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_dictionary_merge(
    base: *const ChengyinDictionary,
    extra: *const ChengyinDictionary,
) -> *mut ChengyinDictionary {
    if base.is_null() || extra.is_null() {
        return ptr::null_mut();
    }
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: caller retains both immutable live handles for this call.
        let (base, extra) = unsafe { (&*base, &*extra) };
        base.0.merge(&extra.0).ok().map_or(ptr::null_mut(), |d| {
            Box::into_raw(Box::new(ChengyinDictionary(Arc::new(d))))
        })
    }))
    .unwrap_or(ptr::null_mut())
}
/// One-shot merge of several immutable dictionaries, so a library of many
/// vocabularies compiles once instead of rebuilding after every pair. NULL is
/// returned unless every entry is live and the union validates.
#[no_mangle]
pub unsafe extern "C" fn chengyin_dictionary_merge_all(
    dictionaries: *const *const ChengyinDictionary,
    count: usize,
) -> *mut ChengyinDictionary {
    if dictionaries.is_null() || count == 0 || count > 64 {
        return ptr::null_mut();
    }
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: the caller supplies `count` live immutable handles.
        let handles = unsafe { std::slice::from_raw_parts(dictionaries, count) };
        let mut borrowed = Vec::with_capacity(count);
        for &handle in handles {
            match unsafe { handle.as_ref() } {
                Some(dictionary) => borrowed.push(dictionary.0.as_ref()),
                None => return ptr::null_mut(),
            }
        }
        Dictionary::merge_all(borrowed)
            .ok()
            .map_or(ptr::null_mut(), |d| {
                Box::into_raw(Box::new(ChengyinDictionary(Arc::new(d))))
            })
    }))
    .unwrap_or(ptr::null_mut())
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_dictionary_entry_count(
    dictionary: *const ChengyinDictionary,
) -> i32 {
    guard(|| {
        // SAFETY: immutable live handle or null, externally retained.
        unsafe { dictionary.as_ref() }.map_or(INVALID, |d| d.0.entry_count() as i32)
    })
}
/// This exporter allocates; never call it from the key path.
#[no_mangle]
pub unsafe extern "C" fn chengyin_dictionary_binary(
    dictionary: *const ChengyinDictionary,
    buffer: *mut u8,
    capacity: usize,
) -> i32 {
    guard(|| {
        // SAFETY: immutable live handle or null, externally retained.
        let Some(d) = (unsafe { dictionary.as_ref() }) else {
            return INVALID;
        };
        let bytes = d.0.to_binary();
        if bytes.len() > MAX_DICTIONARY_BYTES {
            return INVALID;
        }
        if !buffer.is_null() && capacity >= bytes.len() {
            // SAFETY: caller supplies writable initialized capacity, disjoint from d.
            unsafe {
                ptr::copy_nonoverlapping(bytes.as_ptr(), buffer, bytes.len());
            }
        }
        bytes.len() as i32
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_dictionary_free(dictionary: *mut ChengyinDictionary) {
    if !dictionary.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| {
            // SAFETY: caller transfers a live handle from new_tsv exactly once.
            drop(unsafe { Box::from_raw(dictionary) });
        }));
    }
}

#[no_mangle]
pub extern "C" fn chengyin_session_new() -> *mut ChengyinSession {
    catch_unwind(|| Box::into_raw(Box::new(ChengyinSession(Session::new(demo_dictionary())))))
        .unwrap_or(ptr::null_mut())
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_new_with_dictionary(
    dictionary: *const ChengyinDictionary,
) -> *mut ChengyinSession {
    if dictionary.is_null() {
        return ptr::null_mut();
    }
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: live immutable dictionary handle, not concurrently freed.
        let dictionary = unsafe { &*dictionary };
        Box::into_raw(Box::new(ChengyinSession(Session::new(Arc::clone(
            &dictionary.0,
        )))))
    }))
    .unwrap_or(ptr::null_mut())
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_free(session: *mut ChengyinSession) {
    if !session.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| {
            // SAFETY: caller transfers a live session exactly once, without aliases.
            drop(unsafe { Box::from_raw(session) });
        }));
    }
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_set_dictionary(
    session: *mut ChengyinSession,
    dictionary: *const ChengyinDictionary,
) -> i32 {
    guard(|| {
        // SAFETY: caller provides exclusive session and live immutable dictionary,
        // neither concurrently freed; null handles are rejected.
        let Some(session) = (unsafe { session.as_mut() }) else {
            return INVALID;
        };
        let Some(dictionary) = (unsafe { dictionary.as_ref() }) else {
            return INVALID;
        };
        if session.0.set_dictionary(Arc::clone(&dictionary.0)) {
            0
        } else {
            BUSY
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_reset(session: *mut ChengyinSession) -> i32 {
    guard(|| {
        // SAFETY: caller provides exclusive access to a live handle or null.
        let Some(session) = (unsafe { session.as_mut() }) else {
            return INVALID;
        };
        session.0.reset();
        0
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_process(
    session: *mut ChengyinSession,
    key: u32,
    modifiers: u32,
) -> i32 {
    guard(|| {
        // SAFETY: caller provides exclusive access to a live handle or null.
        let Some(session) = (unsafe { session.as_mut() }) else {
            return INVALID;
        };
        let key = match key {
            0x110000 => Key::Space,
            0x110001 => Key::Backspace,
            0x110002 => Key::Escape,
            0x110003 => Key::Enter,
            0x110004 => Key::Up,
            0x110005 => Key::Down,
            0x110006 => Key::Left,
            0x110007 => Key::Right,
            0x110008 => Key::Home,
            0x110009 => Key::End,
            0x11000a => Key::Delete,
            0x11000b => Key::PageUp,
            0x11000c => Key::PageDown,
            0x11000d => Key::Tab,
            0x110010..=0x110018 => Key::Select((key - 0x110010) as usize),
            // Unknown keys are deliberately forwarded to the host.
            _ => char::from_u32(key).map_or(Key::Other, Key::Character),
        };
        // Unknown modifier bits / release events must never trigger composition.
        let result = session.0.process(
            key,
            Modifiers {
                control: modifiers & 1 != 0 || modifiers & !7 != 0,
                alt: modifiers & 2 != 0,
                super_key: modifiers & 4 != 0,
            },
        );
        i32::from(result.handled) | (i32::from(result.limited) << 1)
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_is_association(session: *const ChengyinSession) -> i32 {
    guard(|| {
        // SAFETY: caller retains a live session with external serialization.
        unsafe { session.as_ref() }.map_or(INVALID, |s| i32::from(s.0.is_association()))
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_candidate_count(session: *const ChengyinSession) -> i32 {
    guard(|| {
        // SAFETY: caller provides a live handle with no concurrent mutation, or null.
        unsafe { session.as_ref() }.map_or(INVALID, |s| s.0.candidate_count() as i32)
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_selected(session: *const ChengyinSession) -> i32 {
    guard(|| {
        // SAFETY: caller provides a live handle with no concurrent mutation, or null.
        unsafe { session.as_ref() }.map_or(INVALID, |s| {
            if s.0.candidate_count() == 0 {
                INVALID
            } else {
                s.0.selected() as i32
            }
        })
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_text(
    session: *const ChengyinSession,
    field: u32,
    index: usize,
    buffer: *mut u8,
    capacity: usize,
) -> i32 {
    guard(|| {
        // SAFETY: caller provides a live handle with no concurrent mutation, or null.
        let Some(session) = (unsafe { session.as_ref() }) else {
            return INVALID;
        };
        let mut display = [0u8; chengyin_core::MAX_TEXT_BYTES + chengyin_core::MAX_INPUT_BYTES];
        let value = match field {
            0 => session.0.preedit(),
            1 => session.0.commit(),
            2 => match session.0.candidate(index) {
                Some(c) => c.text,
                None => return INVALID,
            },
            3 => match session.0.candidate(index) {
                Some(c) => c.pinyin,
                None => return INVALID,
            },
            4 => {
                let length = session.0.display_preedit(&mut display);
                std::str::from_utf8(&display[..length])
                    .expect("display consists of validated UTF-8")
            }
            5 => session.0.learning_key(),
            6 => session.0.learning_phrase().map_or("", |pair| pair.0),
            7 => session.0.learning_phrase().map_or("", |pair| pair.1),
            _ => return INVALID,
        };
        let required = value.len() + 1;
        if !buffer.is_null() && capacity >= required {
            // SAFETY: caller provides writable capacity bytes, nonoverlapping with session.
            unsafe {
                ptr::copy_nonoverlapping(value.as_ptr(), buffer, value.len());
                buffer.add(value.len()).write(0);
            }
        }
        required as i32
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_page(session: *const ChengyinSession) -> i32 {
    guard(|| {
        // SAFETY: caller provides a live serialized handle or null.
        unsafe { session.as_ref() }.map_or(INVALID, |s| s.0.page() as i32)
    })
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_session_has_next_page(session: *const ChengyinSession) -> i32 {
    guard(|| {
        // SAFETY: caller provides a live serialized handle or null.
        unsafe { session.as_ref() }.map_or(INVALID, |s| i32::from(s.0.has_next_page()))
    })
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_session_preedit_cursor(session: *const ChengyinSession) -> i32 {
    guard(|| {
        // SAFETY: caller provides a live serialized handle or null.
        unsafe { session.as_ref() }.map_or(INVALID, |s| s.0.preedit_cursor() as i32)
    })
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_session_candidate_consumed(
    session: *const ChengyinSession,
    index: usize,
) -> i32 {
    guard(|| {
        // SAFETY: caller provides a live serialized handle or null.
        unsafe { session.as_ref() }
            .and_then(|s| s.0.candidate_consumed(index))
            .map_or(INVALID, |n| n as i32)
    })
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_session_budget_limited(session: *const ChengyinSession) -> i32 {
    guard(|| {
        // SAFETY: caller provides a live serialized handle or null.
        unsafe { session.as_ref() }.map_or(INVALID, |s| i32::from(s.0.budget_limited()))
    })
}

#[no_mangle]
pub unsafe extern "C" fn chengyin_session_set_selected(
    session: *mut ChengyinSession,
    index: usize,
) -> i32 {
    guard(|| {
        // SAFETY: caller provides exclusive access to a live serialized handle.
        let Some(s) = (unsafe { session.as_mut() }) else {
            return INVALID;
        };
        if s.0.set_selected(index) {
            0
        } else {
            INVALID
        }
    })
}
#[no_mangle]
pub unsafe extern "C" fn chengyin_dictionary_clone(
    dictionary: *const ChengyinDictionary,
) -> *mut ChengyinDictionary {
    catch_unwind(|| {
        // SAFETY: caller supplies a live immutable dictionary or null.
        unsafe { dictionary.as_ref() }.map_or(ptr::null_mut(), |d| {
            Box::into_raw(Box::new(ChengyinDictionary(Arc::clone(&d.0))))
        })
    })
    .unwrap_or(ptr::null_mut())
}
