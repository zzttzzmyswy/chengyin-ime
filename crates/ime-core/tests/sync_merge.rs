// SPDX-License-Identifier: GPL-3.0-or-later
//! Two offline copies of one profile, exchanging bytes.
//!
//! Every test builds profiles out of synthetic confirmations, never a user's history:
//! `learn` records the way a host does (one host-confirmed selection per call), so the
//! rows carry the counters a real device would produce.
//!
//! The properties the merge has to hold are stated once and then exercised from several
//! directions — the same devices in either order, a third device relaying, a restart that
//! drops all in-memory state, a rollback to an older snapshot — because a merge that only
//! converges in the order a test happens to write is not a merge.
use chengyin_core::{DeviceId, MergeOutcome, Profile, SyncError, SyncExport, SyncState};

const A: [u8; 16] = *b"device-aaaaaaaaa";
const B: [u8; 16] = *b"device-bbbbbbbbb";
const C: [u8; 16] = *b"device-ccccccccc";

fn id(bytes: [u8; 16]) -> DeviceId {
    DeviceId::from_bytes(bytes)
}

/// Whether the candidate page would lead with the given text for `key`, i.e. whether the
/// profile treats the row as trustworthy enough to promote.
fn promoted(device: &Device, key: &str, text: &str) -> bool {
    use chengyin_core::{Dictionary, Key, Modifiers, Session};
    use std::sync::Arc;

    let mut source = String::new();
    for i in 0..8 {
        source.push_str(&format!(
            "shi\t字{}\t{}\n",
            char::from_u32(0x4e00 + i).unwrap(),
            80 - i
        ));
    }
    source.push_str(&format!("{key}\t{text}\t1\n"));
    let dictionary = Arc::new(Dictionary::from_tsv(&source).unwrap());
    let mut session = Session::new(dictionary);
    assert!(session.configure(9, true, false));
    assert!(session.set_profile(Arc::new(
        Profile::from_binary(&device.binary()).expect("profile loads")
    )));
    for c in key.chars() {
        session.process(Key::Character(c), Modifiers::default());
    }
    session.candidate(0).is_some_and(|c| c.text == text)
}

/// `n` host-confirmed selections of one `(key, text)` pair.
fn learn(profile: &mut Profile, key: &str, text: &str, n: usize) {
    for _ in 0..n {
        assert!(profile.record_selection(key, text, 0), "{key} => {text}");
    }
}

/// One device: its profile and the sync metadata that explains its counts.
struct Device {
    id: DeviceId,
    profile: Profile,
    state: SyncState,
}

impl Device {
    fn new(id: DeviceId) -> Self {
        Self {
            id,
            profile: Profile::default(),
            state: SyncState::new(id),
        }
    }
    /// A device that has never synced but already carries local learning: the
    /// "initial import" case.
    fn seeded(id: DeviceId, rows: &[(&str, &str, usize)]) -> Self {
        let mut device = Self::new(id);
        for (key, text, n) in rows {
            learn(&mut device.profile, key, text, *n);
        }
        device
    }
    fn export(&self) -> SyncExport {
        self.profile.export_sync(&self.state)
    }
    fn merge(&mut self, peer: &SyncExport) -> Result<MergeOutcome, SyncError> {
        self.state.merge(&mut self.profile, peer)
    }
    /// The count the profile stores for one row.
    fn count(&self, key: &str, text: &str) -> u32 {
        self.profile.row_state(key, text).map_or(0, |row| row.0)
    }
    /// The row's recent `(hits, trials)`, decayed to now.
    fn recent(&self, key: &str, text: &str) -> (u16, u16) {
        self.profile
            .row_state(key, text)
            .map_or((0, 0), |row| (row.1, row.2))
    }
    fn binary(&self) -> Vec<u8> {
        self.profile.to_binary()
    }
    /// Simulate a restart: keep the persisted bytes, drop every in-memory structure, and
    /// rebuild both halves from what a host would have written to disk.
    fn restart(&self) -> Self {
        Self {
            id: self.id,
            profile: Profile::from_binary(&self.binary()).expect("persisted profile reloads"),
            state: self.state.clone(),
        }
    }
    /// One full exchange in both directions.
    fn exchange(&mut self, other: &mut Self) {
        let (mine, theirs) = (self.export(), other.export());
        self.merge(&theirs).unwrap();
        other.merge(&mine).unwrap();
    }
}

/// The card's worked example: a row at a shared base of 3, A confirms once, B twice, and
/// both devices land on 6 — through a replay, a restart and a third device.
#[test]
fn per_device_deltas_sum_across_two_offline_copies() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let mut b = Device::seeded(id(B), &[("shi", "是", 3)]);
    // The first exchange is what makes the shared 3 attributable; before it, neither side
    // can say how much of the other's total it already holds.
    a.exchange(&mut b);
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (3, 3));

    learn(&mut a.profile, "shi", "是", 1);
    learn(&mut b.profile, "shi", "是", 2);
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (4, 5));

    let (a_out, b_out) = (a.export(), b.export());
    a.merge(&b_out).unwrap();
    b.merge(&a_out).unwrap();
    assert_eq!(a.count("shi", "是"), 6, "3 shared + A's 1 + B's 2");
    assert_eq!(b.count("shi", "是"), 6);
    // The strong assertion the design rests on: the devices agree row for row.
    assert_eq!(a.export().rows, b.export().rows);

    // Replay the same envelopes, restart both, then relay through a third device.
    a.merge(&b_out).unwrap();
    b.merge(&a_out).unwrap();
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (6, 6));
    let (mut a, b) = (a.restart(), b.restart());
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (6, 6));
    let mut c = Device::new(id(C));
    c.merge(&a.export()).unwrap();
    c.merge(&b.export()).unwrap();
    assert_eq!(
        c.count("shi", "是"),
        6,
        "a third device must not double-count"
    );
    assert_eq!(c.export().rows, a.export().rows);
    // Relaying C's result back must still not move anything.
    a.merge(&c.export()).unwrap();
    assert_eq!(a.count("shi", "是"), 6);
}

/// Three devices, one answer — whatever order they read each other's files in.
///
/// Each device publishes one file and reads every other device's, which is the per-device
/// layout the WebDAV transport uses: no device ever writes another's file, and a round is
/// complete when everyone has read everyone. A shared base is established first, because that
/// is the state the card's worked example describes — two profiles that never met cannot
/// attribute their shared history, which is a separate, pinned case. From there on the order
/// within a round may not change where the round ends.
#[test]
fn three_devices_converge_whatever_order_they_exchange() {
    let orders: [[usize; 2]; 6] = [[0, 1], [1, 0], [0, 2], [2, 0], [1, 2], [2, 1]];
    let mut answers = Vec::new();
    for order in orders {
        let mut devices = [
            Device::seeded(id(A), &[("shi", "是", 3)]),
            Device::seeded(id(B), &[("zhongguo", "中国", 2)]),
            Device::seeded(id(C), &[("shi", "是", 3)]),
        ];
        // One full mesh round establishes the shared attribution everywhere, so all three hold the
        // same base before any of them learns anything new.
        round(&mut devices, [0, 1]);
        // ...then two of the three learn independently, which is the card's example...
        learn(&mut devices[0].profile, "shi", "是", 1);
        learn(&mut devices[2].profile, "shi", "是", 2);
        // ...and two further rounds, in this order, must land on the same answer.
        for _ in 0..2 {
            round(&mut devices, order);
        }
        let counts: Vec<(&str, u32)> = ["shi", "zhongguo"]
            .iter()
            .map(|key| {
                let text = if *key == "shi" { "是" } else { "中国" };
                (*key, devices[0].count(key, text))
            })
            .collect();
        // The shared 3, plus A's 1, plus C's 2 — the card's example with a third device.
        assert_eq!(counts, [("shi", 6), ("zhongguo", 2)], "order {order:?}");
        for device in &devices {
            assert_eq!(device.count("shi", "是"), 6, "{:?}", device.id);
            assert_eq!(device.count("zhongguo", "中国"), 2, "{:?}", device.id);
            // Everyday evidence agrees too, so the pages cannot differ either.
            assert_eq!(device.recent("shi", "是"), devices[0].recent("shi", "是"));
        }
        answers.push(counts);
    }
    // Every order reaches the same place, not merely a self-consistent one.
    for answer in &answers {
        assert_eq!(answer, &answers[0], "different orders disagreed");
    }
}

/// One mesh round: every pair exchanges once, starting from `first`.
fn round(devices: &mut [Device; 3], first: [usize; 2]) {
    let mut pairs = vec![first];
    for pair in [[0usize, 1usize], [0, 2], [1, 2]] {
        if !pairs.contains(&pair) && !pairs.contains(&[pair[1], pair[0]]) {
            pairs.push(pair);
        }
    }
    for pair in pairs {
        let low = pair[0].min(pair[1]);
        let high = pair[0].max(pair[1]);
        let (left, right) = devices.split_at_mut(high);
        left[low].exchange(&mut right[0]);
    }
}

/// One envelope applied twice is a no-op, byte for byte — including the re-encoded
/// payload, so a worker can rely on it to skip an upload.
#[test]
fn repeated_application_is_byte_identical() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let b = Device::seeded(id(B), &[("zhongguo", "中国", 2), ("shi", "是", 1)]);
    let peer = b.export();
    a.merge(&peer).unwrap();
    let first = a.binary();
    let first_export = a.export().encode();
    for _ in 0..3 {
        assert_eq!(
            a.merge(&peer).unwrap(),
            MergeOutcome::default(),
            "a replay changed something"
        );
    }
    assert_eq!(a.binary(), first);
    assert_eq!(a.export().encode(), first_export);
}

/// A single device's own round trip, and an empty merge, must not touch the profile at
/// all: no count, no `sequence`, not one byte.
#[test]
fn single_device_round_trip_and_empty_merge_are_no_ops() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 4), ("zhongguo", "中国", 2)]);
    let before = a.binary();
    let own = a.export();
    let outcome = a.merge(&own).unwrap();
    assert!(outcome.ignored, "an echo of our own upload is ignored");
    assert_eq!(a.binary(), before);

    let empty = Device::new(id(B)).export();
    assert_eq!(a.merge(&empty).unwrap(), MergeOutcome::default());
    assert_eq!(a.binary(), before);

    // A third-party envelope with no row in common adds the row and leaves the rest alone.
    let unrelated = Device::seeded(id(C), &[("nihao", "你好", 1)]).export();
    let outcome = a.merge(&unrelated).unwrap();
    assert_eq!((outcome.added, outcome.updated), (1, 0));
}

/// A peer's rows reach the candidate page, and both learned rows outrank the raw lexicon.
#[test]
fn a_peer_row_participates_in_ranking_without_moving_local_rows() {
    use chengyin_core::{Dictionary, Key, Modifiers, Session};
    use std::sync::Arc;

    let dictionary = Arc::new(
        Dictionary::from_tsv("shi\t是\t100\nshi\t试\t90\nshi\t士\t80\nshi\t事\t70\n").unwrap(),
    );
    let mut a = Device::seeded(id(A), &[("shi", "事", 6)]);
    let b = Device::seeded(id(B), &[("shi", "试", 9)]);
    a.merge(&b.export()).unwrap();

    let mut session = Session::new(Arc::clone(&dictionary));
    assert!(session.configure(9, true, false));
    assert!(session.set_profile(Arc::new(
        Profile::from_binary(&a.binary()).expect("merged profile loads")
    )));
    for c in "shi".chars() {
        assert!(
            session
                .process(Key::Character(c), Modifiers::default())
                .handled
        );
    }
    // Both learned rows lead their attested competitors: the peer's nine confirmations
    // outrank the local six, and both outrank the raw lexicon.
    assert_eq!(session.candidate(0).unwrap().text, "试");
    assert_eq!(session.candidate(1).unwrap().text, "事");
}

/// The failure this whole module exists to prevent: a merged profile must always load
/// back. A field-wise splice of two files must not, which the fixture below demonstrates.
#[test]
fn merged_profiles_always_load_and_naive_concatenation_does_not() {
    let a = Device::seeded(id(A), &[("shi", "是", 3), ("zhongguo", "中国", 2)]);
    let b = Device::seeded(id(B), &[("nihao", "你好", 5), ("shi", "是", 1)]);
    let mut merged = a.restart();
    merged.merge(&b.export()).unwrap();
    let bytes = merged.binary();
    let reloaded = Profile::from_binary(&bytes).expect("merge output loads");
    assert_eq!(reloaded.entry_count(), 3);

    // A known-wrong implementation: splice B's row records onto A's file and repair the
    // count and CRC. Structurally plausible, and the loader still refuses it, so the
    // assertion is a real check on the invariants rather than on the checksum.
    let spliced = splice_profile_rows(&a.binary(), &b.binary());
    assert!(
        Profile::from_binary(&spliced).is_none(),
        "row-level splicing must be rejected; the merge exists precisely because it is"
    );
}

/// Append `extra`'s row records to `base`'s, repairing the count and the checksum — the
/// most tempting "merge", and the one the loader must keep refusing.
fn splice_profile_rows(base: &[u8], extra: &[u8]) -> Vec<u8> {
    assert_eq!(&base[..8], b"MSWYUSR2");
    assert_eq!(&extra[..8], b"MSWYUSR2");
    let count = |bytes: &[u8]| u32::from_le_bytes(bytes[8..12].try_into().unwrap()) as usize;
    let mut out = base.to_vec();
    out.extend_from_slice(&extra[20..]);
    let total = count(base) + count(extra);
    out[8..12].copy_from_slice(&(total as u32).to_le_bytes());
    // The rows are sorted per file but not across the seam, and every appended row's
    // `sequence` is measured in the other device's clock; those are the invariants the
    // loader must reject.
    let crc = crc32(&out[20..]);
    out[16..20].copy_from_slice(&crc.to_le_bytes());
    out
}

fn crc32(bytes: &[u8]) -> u32 {
    let mut crc = !0u32;
    for &b in bytes {
        crc ^= u32::from(b);
        for _ in 0..8 {
            crc = (crc >> 1) ^ if crc & 1 != 0 { 0xedb8_8320 } else { 0 };
        }
    }
    !crc
}

/// Only a host-confirmed selection trains, and a disabled-learning session trains nothing,
/// so there is nothing for a merge to carry from either.
#[test]
fn only_host_confirmed_selections_produce_mergeable_evidence() {
    use chengyin_core::{Dictionary, Key, Modifiers, Session};
    use std::sync::Arc;

    let dictionary = Arc::new(Dictionary::from_tsv("shi\t是\t100\nshi\t试\t90\n").unwrap());
    // Learning disabled: a selection commits, but no row appears.
    let mut off = Session::new(Arc::clone(&dictionary));
    assert!(off.configure(9, false, false));
    for c in "shi".chars() {
        off.process(Key::Character(c), Modifiers::default());
    }
    off.process(Key::Select(1), Modifiers::default());
    assert_eq!(off.commit(), "试");
    assert!(!off.learn_commit());
    assert_eq!(off.profile().entry_count(), 0);

    // Learning enabled, but the host never acknowledges the write: still nothing.
    let mut unacknowledged = Session::new(Arc::clone(&dictionary));
    assert!(unacknowledged.configure(9, true, false));
    for c in "shi".chars() {
        unacknowledged.process(Key::Character(c), Modifiers::default());
    }
    unacknowledged.process(Key::Select(1), Modifiers::default());
    assert_eq!(unacknowledged.profile().entry_count(), 0);

    // Acknowledged once: exactly one row, one confirmation, and it crosses the wire.
    let mut acknowledged = Session::new(dictionary);
    assert!(acknowledged.configure(9, true, false));
    for c in "shi".chars() {
        acknowledged.process(Key::Character(c), Modifiers::default());
    }
    acknowledged.process(Key::Select(1), Modifiers::default());
    assert!(acknowledged.learn_commit());
    let mut a = Device::new(id(A));
    a.profile = Profile::from_binary(&acknowledged.profile().to_binary()).unwrap();
    let mut b = Device::new(id(B));
    b.merge(&a.export()).unwrap();
    assert_eq!(b.count("shi", "试"), 1);
}

/// A peer may add confirmations but never recent evidence: a row this device has learnt to
/// distrust stays distrusted, so a merge cannot promote a mis-selection.
#[test]
fn a_peer_cannot_manufacture_recent_evidence() {
    let mut a = Device::new(id(A));
    let mut b = Device::new(id(B));
    // One confirmation of 是 on each side, then an exchange so the row is attributable.
    learn(&mut a.profile, "shi", "是", 1);
    learn(&mut b.profile, "shi", "是", 1);
    a.exchange(&mut b);
    assert_eq!(a.recent("shi", "是"), (1, 1));

    // A then misses 是 seven times: one hit in eight opportunities, below the quality
    // floor both promotion bands apply.
    for _ in 0..7 {
        assert!(a.profile.record_selection("shi", "试", 0));
    }
    assert_eq!(
        a.recent("shi", "是"),
        (1, 8),
        "one hit in eight opportunities"
    );

    // B keeps confirming it, which must not restore A's confidence in the row.
    learn(&mut b.profile, "shi", "是", 19);
    a.merge(&b.export()).unwrap();

    // The shared 1 sits in the row's base, so A's 19 new confirmations are what B adds.
    assert_eq!(
        a.count("shi", "是"),
        20,
        "counts still accumulate across devices"
    );
    assert_eq!(
        a.recent("shi", "是"),
        (1, 20),
        "hits take the minimum, trials the maximum: evidence only ever weakens"
    );
    // The decisive assertion: the row is still not promoted, whatever the count says.
    assert!(
        !promoted(&a, "shi", "是"),
        "a peer may not restore lost confidence"
    );
}

/// Decay is a function of the local clock and a merge never advances it, so evidence that
/// had decayed stays decayed — syncing cannot make an old row look recent.
#[test]
fn merging_never_refreshes_decayed_evidence() {
    let mut a = Device::new(id(A));
    learn(&mut a.profile, "shi", "是", 4);
    let fresh = a.recent("shi", "是");
    assert_eq!(fresh, (4, 4));

    // Three epochs of unrelated typing: each epoch halves the recent counters.
    learn(&mut a.profile, "nihao", "你好", 768);
    let decayed = a.recent("shi", "是");
    assert!(decayed.0 < fresh.0, "the row decayed locally: {decayed:?}");
    let clock = a.profile.event_clock();

    let peer = Device::seeded(id(B), &[("zhongguo", "中国", 1)]).export();
    a.merge(&peer).unwrap();
    assert_eq!(
        a.recent("shi", "是"),
        decayed,
        "a merge left the decayed row's evidence exactly where it was"
    );
    assert_eq!(
        a.profile.event_clock(),
        clock,
        "and did not advance the clock"
    );
}

/// Rolling back to an older snapshot and replaying it forwards changes nothing the newer
/// snapshot had already established.
#[test]
fn a_rolled_back_snapshot_cannot_walk_counts_backwards() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let mut b = Device::seeded(id(B), &[("shi", "是", 3)]);
    a.exchange(&mut b);
    let old_b = b.export();

    learn(&mut b.profile, "shi", "是", 2);
    a.merge(&b.export()).unwrap();
    assert_eq!(a.count("shi", "是"), 5);

    // B's machine is restored from a backup taken before those two confirmations. Its sync
    // metadata travels with the backup, but the profile does not.
    let mut rolled_back = Device::seeded(id(B), &[("shi", "是", 3)]);
    rolled_back.state = b.state.clone();
    rolled_back.merge(&a.export()).unwrap();
    assert_eq!(
        rolled_back.count("shi", "是"),
        5,
        "a stale local snapshot must not lose the confirmations a peer already reported"
    );
    // And feeding the old envelope back to A must not lower A's total either.
    a.merge(&old_b).unwrap();
    assert_eq!(a.count("shi", "是"), 5);
}

/// Different words and the same word behave differently: a peer's new word arrives with its
/// own count, while a peer's confirmation of a shared word raises the shared number.
#[test]
fn distinct_words_are_added_and_the_same_word_is_summed() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let mut b = Device::seeded(id(B), &[("shi", "是", 3)]);
    a.exchange(&mut b);
    assert_eq!(a.count("shi", "是"), 3);

    learn(&mut b.profile, "shi", "是", 1);
    let outcome = a.merge(&b.export()).unwrap();
    assert_eq!(outcome.added, 0, "both rows were already known");
    assert_eq!(outcome.updated, 1);
    assert_eq!(a.count("shi", "是"), 4, "3 shared + B's 1");

    // A brand-new word from B arrives with its own count and its own row.
    let mut c = Device::seeded(id(C), &[("nihao", "你好", 2)]);
    let outcome = a.merge(&c.export()).unwrap();
    assert_eq!((outcome.added, outcome.updated), (1, 0));
    assert_eq!(a.count("nihao", "你好"), 2);
    c.merge(&a.export()).unwrap();
    // C learns the row as its own (base 0) because A's envelope reported no base for it;
    // what has to match is the *count*, and every later exchange keeps it that way.
    assert_eq!(a.count("nihao", "你好"), c.count("nihao", "你好"));
    c.merge(&a.export()).unwrap();
    a.merge(&c.export()).unwrap();
    assert_eq!(a.export().rows, c.export().rows);
}

/// At the capacity limit a merge is refused whole rather than evicting the user's own rows.
#[test]
fn a_full_profile_refuses_an_oversized_merge_without_losing_local_rows() {
    let mut a = Device::new(id(A));
    // `record` rather than `record_selection`: the latter observes every competing reading
    // of the same key and would evict these rows long before the limit.
    for i in 0..chengyin_core::MAX_PROFILE_RECORDS {
        assert!(a.profile.record(
            "shi",
            &format!("词{}", char::from_u32(0x4e00 + i as u32).unwrap())
        ));
    }
    assert_eq!(a.profile.entry_count(), chengyin_core::MAX_PROFILE_RECORDS);
    let before = a.binary();

    let b = Device::seeded(id(B), &[("zhongguo", "中国", 1)]);
    assert_eq!(a.merge(&b.export()), Err(SyncError::Full));
    assert_eq!(
        a.binary(),
        before,
        "a refused merge left every local row where it was"
    );
}

/// A synced clear is a replicated boundary: a payload from before it never comes back, a
/// confirmation made *after* it arrives, and learning the same row again starts from its own
/// count. Per the confirmed product decision the clear removes the same learning everywhere it
/// has reached, which is why B is told about it before it learns anything new.
#[test]
fn a_clear_boundary_stops_old_evidence_but_admits_new_confirmations() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let mut b = Device::seeded(id(B), &[("shi", "是", 2)]);
    a.exchange(&mut b);
    // B's snapshot predates A's clear, so it must not resurrect anything.
    let stale = b.export();
    a.state.clear(&mut a.profile);
    assert_eq!(a.profile.entry_count(), 0);
    let outcome = a.merge(&stale).unwrap();
    assert!(outcome.cleared, "the stale envelope was discarded");
    assert_eq!(
        a.profile.entry_count(),
        0,
        "cleared learning stayed cleared"
    );

    // The clear reaches B, which is the confirmed rule: one clear removes the same learning
    // everywhere it has reached. B is left holding nothing for that row either.
    b.merge(&a.export()).unwrap();
    assert_eq!(b.count("shi", "是"), 0, "the clear reached B");

    // B confirms the row again *after* the clear: that is new evidence and crosses.
    learn(&mut b.profile, "shi", "是", 1);
    a.merge(&b.export()).unwrap();
    assert_eq!(
        a.count("shi", "是"),
        1,
        "only the confirmation after the clear (B held 3 before it)"
    );

    // A itself learns it again; that total is A's, and it travels as such.
    learn(&mut a.profile, "shi", "是", 1);
    assert_eq!(a.count("shi", "是"), 2);
    let mut c = Device::new(id(C));
    c.merge(&a.export()).unwrap();
    assert_eq!(c.count("shi", "是"), 2);
}

/// An envelope that is corrupt, truncated, of an unknown version or internally
/// contradictory is refused, and the local profile is untouched by the refusal.
#[test]
fn malformed_envelopes_are_refused_without_touching_the_profile() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let good = Device::seeded(id(B), &[("zhongguo", "中国", 2)]).export();
    let bytes = good.encode();
    let before = a.binary();
    let state_before = a.state.clone();

    // Truncated at every plausible boundary: the decoder refuses rather than partially read.
    for cut in [0, 8, 20, 43, bytes.len() - 1] {
        assert!(
            SyncExport::decode(&bytes[..cut]).is_err(),
            "a truncated envelope ({cut} bytes) must not decode"
        );
    }

    // One flipped byte in the payload: the checksum catches it.
    let mut corrupted = bytes.clone();
    let at = bytes.len() - 1;
    corrupted[at] ^= 0xff;
    assert_eq!(SyncExport::decode(&corrupted), Err(SyncError::Checksum));

    // An unknown future version is refused rather than partially interpreted.
    let mut future = bytes.clone();
    future[8..10].copy_from_slice(&(chengyin_core::SYNC_VERSION + 1).to_le_bytes());
    assert_eq!(
        SyncExport::decode(&future),
        Err(SyncError::UnsupportedVersion(
            chengyin_core::SYNC_VERSION + 1
        ))
    );

    // Wrong magic: not even our format.
    let mut foreign = bytes.clone();
    foreign[0] = b'X';
    assert_eq!(SyncExport::decode(&foreign), Err(SyncError::BadMagic));

    // An envelope claiming the local device's own identity is ignored, so a stale echo
    // cannot overwrite newer local counters.
    let mut echo = Device::seeded(id(A), &[("shi", "是", 1)]).export();
    echo.clock = a.profile.event_clock() + 10;
    let outcome = a.merge(&echo).unwrap();
    assert!(outcome.ignored);
    assert_eq!(a.binary(), before);

    // A key that is not the canonical lowercase spelling of its own row is refused.
    let mut invalid = good.clone();
    invalid.rows[0].key = "ZHONGGUO".to_owned();
    assert_eq!(
        SyncExport::decode(&invalid.encode()),
        Err(SyncError::Invalid)
    );
    assert_eq!(a.state, state_before, "no refusal mutated the sync state");
}

/// The wire form round-trips exactly, and re-encoding a decoded envelope is stable.
#[test]
fn the_envelope_round_trips_and_re_encodes_identically() {
    let a = Device::seeded(
        id(A),
        &[
            ("shi", "是", 3),
            ("zhongguo", "中国", 2),
            ("nihao", "你好", 1),
        ],
    );
    let export = a.export();
    let bytes = export.encode();
    let decoded = SyncExport::decode(&bytes).expect("our own bytes decode");
    assert_eq!(decoded, export);
    assert_eq!(decoded.encode(), bytes);
    assert!(bytes.len() <= chengyin_core::MAX_SYNC_BYTES);
}

/// The old profile formats still load, still write `MSWYUSR2`, and take part in a merge as
/// an initial import.
#[test]
fn legacy_profiles_still_load_and_join_a_merge() {
    // A hand-built MSWYUSR1 row, exactly as an earlier build wrote it.
    let key = "shi";
    let text = "是";
    let mut legacy = b"MSWYUSR1".to_vec();
    for n in [1u32, 10, 0] {
        legacy.extend_from_slice(&n.to_le_bytes());
    }
    legacy.extend_from_slice(&(key.len() as u16).to_le_bytes());
    legacy.extend_from_slice(&(text.len() as u16).to_le_bytes());
    for n in [10u32, 5] {
        legacy.extend_from_slice(&n.to_le_bytes());
    }
    legacy.extend_from_slice(key.as_bytes());
    legacy.extend_from_slice(text.as_bytes());
    let crc = crc32(&legacy[20..]);
    legacy[16..20].copy_from_slice(&crc.to_le_bytes());

    let migrated = Profile::from_binary(&legacy).expect("v1 loads");
    assert_eq!(&migrated.to_binary()[..8], b"MSWYUSR2");

    let mut a = Device::new(id(A));
    a.profile = migrated;
    let peer = Device::seeded(id(B), &[("shi", "是", 2), ("zhongguo", "中国", 1)]).export();
    a.merge(&peer).unwrap();
    // The v1 count and the peer's overlap cannot be attributed, so the larger total stands
    // and the peer's genuinely new row arrives at its own count.
    assert_eq!(
        a.count("shi", "是"),
        10,
        "initial import keeps the larger total"
    );
    assert_eq!(a.count("zhongguo", "中国"), 1);
    let reloaded = Profile::from_binary(&a.binary()).expect("the merged result loads");
    assert_eq!(reloaded.entry_count(), 2);
}

/// Every peer a device has met survives a restart, however many there are.
///
/// The peers section is walked by length, so its header has to carry the count rather than "has
/// any peer". A one-bit answer still decoded for a single peer and made a device with two peers'
/// state undecodable — and a caller that keeps its old metadata on a failed decode would silently
/// forget the extra peers and start re-importing their rows as shared history.
#[test]
fn metadata_round_trips_every_peer_the_device_has_met() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 2)]);
    for peer in [id(B), id(C)] {
        let mut other = Device::seeded(peer, &[("nihao", "你好", 1)]);
        a.exchange(&mut other);
    }
    let bytes = a.state.encode();
    let restored = SyncState::decode(&bytes).expect("metadata with two peers decodes");
    assert_eq!(restored, a.state);
    assert_eq!(restored.encode(), bytes);

    // And the memory really is what attributes the pair's later work: with both peers known, a
    // word A and B each confirm after the meeting sums instead of collapsing into a base.
    let (mut a, mut b, mut c) = (
        Device::seeded(id(A), &[("shi", "是", 2)]),
        Device::seeded(id(B), &[("shi", "是", 2)]),
        Device::seeded(id(C), &[("shi", "是", 2)]),
    );
    a.exchange(&mut b);
    a.exchange(&mut c);
    let mut after_restart = Device {
        id: a.id,
        profile: Profile::from_binary(&a.binary()).unwrap(),
        state: SyncState::decode(&a.state.encode()).unwrap(),
    };
    assert_eq!(after_restart.state.peers_count(), 2);
    learn(&mut after_restart.profile, "nihao", "你好", 1);
    learn(&mut b.profile, "nihao", "你好", 2);
    after_restart.exchange(&mut b);
    assert_eq!(
        (
            after_restart.count("nihao", "你好"),
            b.count("nihao", "你好")
        ),
        (3, 3),
        "both peers were remembered across the restart, so the new word is attributed and sums"
    );
}

/// The sync metadata itself round-trips, survives a damaged file, and is what lets a merge
/// deduplicate after a restart. Losing it is safe: the profile still loads.
#[test]
fn the_sync_metadata_round_trips_and_a_damaged_copy_is_refused() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let mut b = Device::seeded(id(B), &[("zhongguo", "中国", 2), ("shi", "是", 1)]);
    a.exchange(&mut b);
    learn(&mut a.profile, "shi", "是", 2);

    let bytes = a.state.encode();
    let restored = SyncState::decode(&bytes).expect("our own metadata decodes");
    assert_eq!(restored, a.state);
    assert_eq!(restored.encode(), bytes, "re-encoding is stable");

    // A damaged copy is refused rather than partially applied.
    let mut damaged = bytes.clone();
    let at = bytes.len() - 1;
    damaged[at] ^= 0xff;
    assert!(SyncState::decode(&damaged).is_none());
    assert!(SyncState::decode(&bytes[..bytes.len() - 1]).is_none());
    // An *envelope* is not metadata: the two formats are separately identified on purpose.
    assert!(SyncState::decode(&a.export().encode()).is_none());

    // Losing the metadata costs only deduplication: the profile still loads and its counts
    // are unchanged, and the next merge folds the peer's evidence in as an initial import.
    let mut amnesiac = Device {
        id: a.id,
        profile: Profile::from_binary(&a.binary()).unwrap(),
        state: SyncState::new(a.id),
    };
    let before = amnesiac.count("shi", "是");
    assert_eq!(before, a.count("shi", "是"));
    amnesiac.merge(&b.export()).unwrap();
    assert!(
        amnesiac.count("shi", "是") >= before,
        "a merge after losing the metadata never loses the local count"
    );
}

/// A wrong implementation is caught by this suite: the obvious "keep the larger total"
/// merge loses one side's confirmations. The fixture asserts both that the wrong answer is
/// wrong and that the real merge does not produce it, so the test cannot silently pass
/// against a regression.
#[test]
fn a_known_wrong_merge_loses_counts_and_this_suite_detects_it() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let mut b = Device::seeded(id(B), &[("shi", "是", 3)]);
    a.exchange(&mut b);
    learn(&mut a.profile, "shi", "是", 1);
    learn(&mut b.profile, "shi", "是", 2);

    // The wrong implementation: `max` of the two totals. It is idempotent, so it passes every
    // property except the one that matters, and it silently drops B's second confirmation.
    let wrong = a.count("shi", "是").max(b.count("shi", "是"));
    assert_eq!(wrong, 5, "max(4, 5) loses one confirmation");

    let (a_out, b_out) = (a.export(), b.export());
    a.merge(&b_out).unwrap();
    b.merge(&a_out).unwrap();
    assert_eq!(a.count("shi", "是"), 6);
    assert_ne!(
        a.count("shi", "是"),
        wrong,
        "the real merge must not produce the max() answer"
    );
    assert_eq!(b.count("shi", "是"), 6, "and both devices agree");

    // The same check from the JSON-free side: a row's total is the sum of its contributors.
    for device in [&a, &b] {
        let row = device
            .export()
            .rows
            .into_iter()
            .find(|r| r.key == "shi")
            .expect("the row crosses");
        let summed: u32 = row
            .contributors
            .iter()
            .map(|(_, base, total)| total - base)
            .fold(row.base(), |sum, delta| sum.saturating_add(delta));
        assert_eq!(summed, 6, "contributors must sum to the row's count");
    }
}

// ---------------------------------------------------------------------------------------------
// Replicated clear: the cases the review asked for, all through the public API with synthetic
// selections, real byte exchange and a restart that reads both halves back from bytes.
// ---------------------------------------------------------------------------------------------

/// Re-delivering the same clear changes nothing, and a delayed pre-clear snapshot cannot bring
/// anything back — the two properties that make the clear safe to retry over a real transport.
#[test]
fn replaying_a_clear_and_a_late_snapshot_neither_restore_nor_erase() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let mut b = Device::seeded(id(B), &[("shi", "是", 3)]);
    a.exchange(&mut b);
    let before_clear = b.export();

    a.state.clear(&mut a.profile);
    let clear = a.export();
    b.merge(&clear).unwrap();
    assert_eq!(b.count("shi", "是"), 0, "the clear reached B");

    // The same clear again, and the pre-clear snapshot after it.
    for _ in 0..3 {
        b.merge(&clear).unwrap();
        b.merge(&before_clear).unwrap();
        assert_eq!(b.count("shi", "是"), 0, "a replay restored something");
    }
    // A restart on both sides, then the same two envelopes once more.
    let (mut a, mut b) = (a.restart(), b.restart());
    assert_eq!((a.count("shi", "是"), b.count("shi", "是")), (0, 0));
    b.merge(&clear).unwrap();
    b.merge(&before_clear).unwrap();
    assert_eq!(
        b.count("shi", "是"),
        0,
        "cleared learning came back after a restart"
    );

    // A confirmation made after the clear still arrives, once.
    learn(&mut a.profile, "shi", "是", 1);
    b.merge(&a.export()).unwrap();
    assert_eq!(b.count("shi", "是"), 1);
    b.merge(&a.export()).unwrap();
    assert_eq!(
        b.count("shi", "是"),
        1,
        "the replay doubled the new confirmation"
    );
}

#[test]
fn a_local_reset_keeps_the_previous_clear_boundary_across_restart() {
    let mut a = Device::new(id(A));
    let mut b = Device::new(id(B));
    a.exchange(&mut b);
    learn(&mut b.profile, "shi", "是", 2);
    a.merge(&b.export()).unwrap();
    a.state.clear(&mut a.profile);
    let clear = a.export();
    assert!(!clear.cleared.is_empty());
    learn(&mut a.profile, "nihao", "你好", 1);

    let saved = (a.binary(), a.state.encode());
    for invalid in [A, B, [0; 16]] {
        assert_eq!(
            a.state.reset_local_source(&mut a.profile, id(invalid)),
            Err(SyncError::Invalid)
        );
        assert_eq!((a.binary(), a.state.encode()), saved);
    }

    a.state.reset_local_source(&mut a.profile, id(C)).unwrap();
    a.state = SyncState::decode(&a.state.encode()).unwrap();
    let reset = SyncExport::decode(&a.export().encode()).unwrap();
    assert_eq!(reset.device, id(C));
    assert_eq!((reset.clock, reset.cleared_at), (0, 0));
    assert!(reset.rows.is_empty());
    assert_eq!(reset.generation, clear.generation);
    assert_eq!(reset.cleared, clear.cleared);
    b.merge(&reset).unwrap();
    assert_eq!(b.count("shi", "是"), 0);
    learn(&mut b.profile, "shi", "是", 1);
    b.merge(&reset).unwrap();
    assert_eq!(b.count("shi", "是"), 1);
    assert_eq!(b.count("nihao", "你好"), 0);
}

/// A clear must not erase learning the other device has not uploaded. That independent
/// confirmation belongs to the other device's own work, not to the content being cleared.
#[test]
fn a_clear_keeps_an_unpublished_confirmation_on_the_other_device() {
    let mut a = Device::seeded(id(A), &[("shi", "是", 3)]);
    let mut b = Device::seeded(id(B), &[("shi", "是", 3)]);
    a.exchange(&mut b);
    // B learns something of its own and does not upload it.
    learn(&mut b.profile, "nihao", "你好", 1);

    a.state.clear(&mut a.profile);
    // B adopts the clear: the shared row goes, the private one stays.
    b.merge(&a.export()).unwrap();
    assert_eq!(b.count("shi", "是"), 0, "the shared row was cleared");
    assert_eq!(
        b.count("nihao", "你好"),
        1,
        "an unpublished confirmation of B's own must survive A's clear"
    );
    // And it reaches A on the next exchange, as B's contribution.
    a.merge(&b.export()).unwrap();
    assert_eq!(a.count("nihao", "你好"), 1);
}

/// The reviewer's second case: a row B uploaded but A never downloaded is still removed by A's
/// clear, because the clear reaches the same learning wherever it has landed.
#[test]
fn a_clear_covers_a_record_the_clearing_device_never_downloaded() {
    let mut a = Device::new(id(A));
    let b = Device::seeded(id(B), &[("nihao", "你好", 1)]);
    // B publishes; A has not fetched it. The transport fetches what the remote publishes before
    // treating a clear as complete, which is what lets the clear name a record A never downloaded.
    let on_the_server = b.export();
    a.state.clear_covering(&mut a.profile, &on_the_server.rows);
    let after = a.restart();
    let (mut a, mut b) = (after, b.restart());
    // A finally fetches, then publishes its clear.
    a.merge(&on_the_server).unwrap();
    assert_eq!(
        a.count("nihao", "你好"),
        0,
        "the clear covers what it never saw"
    );
    b.merge(&a.export()).unwrap();
    assert_eq!(
        (a.count("nihao", "你好"), b.count("nihao", "你好")),
        (0, 0),
        "neither replica keeps a record the clear covered"
    );
}

/// The reviewer's third case, extended: a word two devices first confirm *after* sync was
/// enabled sums, and keeps summing through reversed order, a third device and a repeat upload.
#[test]
fn a_word_first_confirmed_after_sync_sums_in_every_order() {
    for reversed in [false, true] {
        let mut a = Device::seeded(id(A), &[("shi", "是", 1)]);
        let mut b = Device::seeded(id(B), &[("shi", "是", 1)]);
        // Sync is running: each side has folded in the other's envelope once.
        a.exchange(&mut b);
        // Both first confirm the same new word, 1 and 2 times.
        learn(&mut a.profile, "nihao", "你好", 1);
        learn(&mut b.profile, "nihao", "你好", 2);
        let (a_out, b_out) = (a.export(), b.export());
        if reversed {
            b.merge(&a_out).unwrap();
            a.merge(&b_out).unwrap();
        } else {
            a.merge(&b_out).unwrap();
            b.merge(&a_out).unwrap();
        }
        assert_eq!(a.count("nihao", "你好"), 3, "reversed={reversed}");
        assert_eq!(b.count("nihao", "你好"), 3, "reversed={reversed}");

        // A repeat upload of the same envelope changes nothing.
        a.merge(&b_out).unwrap();
        b.merge(&a_out).unwrap();
        assert_eq!((a.count("nihao", "你好"), b.count("nihao", "你好")), (3, 3));

        // A third device that receives both lands on the same number.
        let mut c = Device::new(id(C));
        c.merge(&a.export()).unwrap();
        c.merge(&b.export()).unwrap();
        assert_eq!(
            c.count("nihao", "你好"),
            3,
            "a third device must not double it"
        );
        c.merge(&a.export()).unwrap();
        assert_eq!(c.count("nihao", "你好"), 3, "nor on a repeat");
    }
}
