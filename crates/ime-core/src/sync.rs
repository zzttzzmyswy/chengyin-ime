// SPDX-License-Identifier: GPL-3.0-or-later
//! Replayable merge of learned selections between offline copies of one profile.
//!
//! Transport is somebody else's problem: this module only turns a [`Profile`] into an
//! envelope and folds a peer's envelope back in. Both directions are pure,
//! deterministic and bounded, so a desktop worker, a test and a future Android host all
//! run exactly this code.
//!
//! # Why an export is not a profile file
//!
//! `MSWYUSR2` is a *local* snapshot. Its rows are sorted by `(key, text)`, each carries
//! an event `sequence` from this device's monotonic counter, and
//! [`Profile::from_binary`] rejects the file **whole** if either invariant breaks. Two
//! devices' files therefore cannot be concatenated or field-wise unioned: the result is
//! unsorted, or dated in two incomparable clocks, and the loader refuses it. A user
//! experiences that refusal as "all my learning vanished", which is the failure this
//! module exists to prevent. A peer's payload is therefore parsed into row state and
//! re-dated into the receiving device's clock.
//!
//! # The model: a shared base plus per-device confirmations
//!
//! A row's count is not one number to take a maximum of. It decomposes as
//!
//! ```text
//! count(key, text) = base + own + Σ peer_delta[device]
//! ```
//!
//! where `base` is the mass both devices already shared when they first met, `own` is
//! what this device confirmed beyond it, and each `peer_delta` is what one peer
//! confirmed beyond it. `own` is *derived*, never stored: it is the profile's count
//! minus everything else, so ordinary local learning raises it by exactly one and
//! `Profile::record` needs no sync hook at all.
//!
//! The task card's worked example: a row sits at a shared base of 3, A then confirms it
//! once and B twice. B's envelope reports base 3 and its own total 5; A's reports base 3
//! and total 4. Both devices compute `3 + own + peer_delta` and land on `3 + 1 + 2 = 6`.
//! Replaying either envelope, restarting either side, or relaying through a third device
//! still gives 6, because a delta is identified by its device and raised to the larger
//! of the two, never added twice. A maximum cannot do this: `max(4, 5) = 5` silently
//! loses B's second confirmation.
//!
//! The profile's own `count` stays the plain local total, so ranking, eviction and the
//! `MSWYUSR1`/`MSWYUSR2` format are untouched. The base and the deltas that explain it
//! are sync metadata, held in [`SyncState`] beside the profile and serialized
//! separately: an existing profile still loads, an older build can still write it, and
//! losing the metadata costs only the deduplication described below.
//!
//! # The first migration, and the exact boundary of what is knowable
//!
//! Two profiles that were never related carry no provenance for their rows, and no
//! exchange of counters can recover it. The card asks for that boundary to be stated
//! rather than papered over, so it is one explicit, pinned case:
//!
//! * **Initial import** — this device holds a row and the peer's envelope carries no
//!   base for it. The shared part is unknowable, so the smaller of the two totals becomes
//!   the row's base, recorded identically by both sides. The result never inflates (a
//!   habit both devices share is not counted twice) and converges, because both compare
//!   the same pair of totals and keep the same winner.
//! * **After that first exchange** — exact accounting. Both sides hold the same base, so
//!   every later confirmation is attributed to its device and deduplicated for good. The
//!   3 → 6 example above is this case, which is why it needs one completed sync before
//!   the two confirmations rather than two profiles that never met.
//! * **Losing the metadata** — a profile whose [`SyncState`] was deleted is back to the
//!   initial-import case for the rows it already holds, so one merge may fold its own
//!   recent deltas into a base. A full exchange afterwards restores agreement, and the
//!   counts recover to at most the true total, never above it: a base is a maximum and
//!   every later step is a maximum or an attributed sum.
//!
//! "After that first exchange" has to include an exchange that carried **nothing**, which
//! is exactly what two freshly installed devices do before either has learnt a word. That
//! meeting must be remembered: the pair is now a synced set, so the word both confirm
//! afterwards is attributed and sums (1 + 2 = 3) instead of being taken for shared history
//! (min(1, 2) = 1, the base, plus max = 2). Recording it is all [`SyncState`]'s `peers`
//! list does — one 16-byte device identity per peer — and omitting it turned two clean
//! installs into a permanent "initial import" and silently lost one side's confirmation.
//! A peer is remembered whatever its envelope contained, including a device that has never
//! learnt anything: only the ordering of the first contact changes what a later merge means.
//!
//! # Other merge rules
//!
//! * Identity is `(key, text)`, the pair the loader keeps unique and sorted.
//! * Recent evidence (`hits`/`trials`) takes the **conservative** side across devices:
//!   `hits` the minimum, `trials` the maximum. Decay is irreversible and epochs are
//!   device-local, so this is the only combination that cannot invent recent evidence. A
//!   peer can never promote a row this device has learnt to distrust.
//! * A row no peer mentioned keeps its counters *and* its `sequence`, so a single-device
//!   round trip and an empty merge are byte-for-byte no-ops, and a merge never rewrites
//!   local recency order.
//! * A row arriving for the first time is dated at "now" — this device's current event
//!   clock — the only point in local time it can honestly claim, and one the loader
//!   accepts (`0 < sequence <= profile.sequence`).
//! * The local event clock is never renumbered, so a merge can neither make decayed
//!   evidence look fresh nor reorder what this device already knew.
//! * Capacity is never resolved by dropping a row mid-merge: an envelope that would
//!   exceed [`MAX_PROFILE_RECORDS`] is refused whole, so a peer cannot evict the local
//!   user's rows. A local confirmation still evicts by the profile's own rule.
//!
//! # Clear: a replicated boundary on *contributions*, not on rows
//!
//! There are no per-row tombstones. The two ways a row disappears on its own — capacity
//! eviction and the quality floor — are local *derived* state recomputed from the same
//! rules on every device, so a merge reinstates a row whose evidence a peer still holds.
//! That is the current, pinned behaviour.
//!
//! "Clear learning" is a real causal boundary, and the confirmed product rule is that with
//! sync on, **one clear removes the same learning everywhere it has reached** — including
//! records another device uploaded that the clearing device never downloaded. It is handled
//! without trusting wall-clock time, and — the correction this revision makes — without
//! treating a row as all-or-nothing.
//!
//! Deleting a whole row on receipt was the defect: it also deleted confirmations the clear
//! never covered. Three cases prove it, and each has a test in `pr66_clear_lifecycle`:
//!
//! 1. A word both devices already share, which B confirms again while offline. A's clear
//!    covered the *shared* confirmation, not B's new one, yet the whole-row deletion took
//!    both.
//! 2. A word B re-learns after receiving the clear. Re-delivering the same clear (the
//!    transport is allowed to retry) deleted the re-learned confirmation.
//! 3. A word learned while offline, after the clear, when the clearing device reconnects and
//!    finally names the records it had never downloaded.
//!
//! So the boundary is recorded per **source device**, as an amount:
//!
//! ```text
//! surviving[device] = max(0, lifetime[device] - covered[device])
//! ```
//!
//! `lifetime` is everything that device has ever confirmed for the row; `covered` is how
//! much of it the clear removed. A clear raises `covered` and never lowers `lifetime`, so a
//! confirmation made after it simply sits above the line and survives, on the re-learning
//! device, on the clearing device, and on any third replica. Because both numbers belong to
//! one device, no two clocks are ever compared, and because `covered` only rises, applying
//! the same clear twice is a no-op.
//!
//! A clear is identified by a replicated `generation`, which a peer may only raise. An
//! envelope from an older generation is a delayed snapshot and is discarded whole, so
//! replaying a pre-clear upload resurrects nothing.
//!
//! ## The transport's half of the contract
//!
//! A record the clearing device never downloaded cannot be named by the clear it issues,
//! because that device does not know it exists. Two calls cover that:
//!
//! * [`SyncState::clear_covering`] — a clear that already knows what the remote publishes
//!   (`clear(profile)` is the same call with an empty list).
//! * [`SyncState::extend_clear`] — the **reconnect** half: after an offline clear, once the
//!   transport can finally read the remote, it passes what is published there and the same
//!   clear's boundary is widened to name those records. It deliberately does not touch this
//!   device's own contribution, so work confirmed between the clear and the reconnect — the
//!   card's third case — survives.
//!
//! Both halves persist through the sync metadata, and a device that fails between them
//! re-runs `extend_clear` on the next round: the boundary is idempotent, so the pending
//! clear is completed rather than lost.
//!
//! ### What confirms an upload
//!
//! Nothing here reports whether a particular envelope reached the remote. A transport that
//! needs that answer must get it **from the transport**: mark the exact bytes it uploaded —
//! they are deterministic for a given profile and metadata, so a digest identifies one
//! snapshot — and treat a successful write (or the remote's own ETag/length echo) as the
//! receipt. It must not be inferred from the core's bookkeeping, and in particular not from
//! the clear boundary: that figure says how much of a row's history a clear removed, which is
//! unrelated to whether the row has been uploaded.
//!
//! A receipt-shaped accessor used to sit here and got this wrong — it compared a row's own
//! lifetime against the amount a clear had covered, so a confirmation the peer had already
//! handed back still counted as unpublished, and a cleared row counted as published. It had no
//! production caller, so it was withdrawn rather than repaired; the case it was meant to
//! answer is covered by the reconnect contract above, which needs no receipt because
//! `extend_clear` only ever widens a boundary and can be retried.
//!
//! The residual boundary, stated rather than hidden: a transport that never reads the remote
//! cannot name what it never saw, so a record another device published and this one has
//! never downloaded is removed by that other device applying the clear, not by the clearer.
use crate::profile::{valid, RowState};
use crate::{Profile, MAX_PROFILE_BYTES, MAX_PROFILE_RECORDS};
use std::collections::{BTreeMap, BTreeSet};

/// Wire identifier of the envelope this build writes.
pub const SYNC_MAGIC: &[u8; 8] = b"MSWYSYN1";
/// The only envelope version this build accepts or produces.
///
/// Raised to 2 when the clear boundary became a per-source amount: a version-1 tombstone
/// carries a single `through` figure and would be misread as a device list, so the two
/// layouts must not share a version number.
pub const SYNC_VERSION: u16 = 2;
/// A peer's envelope is bounded like a profile plus its per-row metadata, so one hostile
/// or truncated file cannot exhaust memory.
pub const MAX_SYNC_BYTES: usize = MAX_PROFILE_BYTES + 64 * 1024;
/// At most this many devices may be attributed in one row before the metadata would grow
/// without bound. A desktop, a phone, a tablet and a repaired install are nowhere near it.
pub const MAX_CONTRIBUTORS: usize = 16;
/// Maximum number of remote identities that one local metadata file can restore.
const MAX_PEERS: usize = 64;
/// The longest spelling a row identity can hold, restated so decoding cannot drift from
/// the profile's own limit.
pub const MAX_SYNC_KEY_BYTES: usize = 63;
/// The longest text a row identity can hold.
pub const MAX_SYNC_TEXT_BYTES: usize = 256;
/// The sync metadata file's own magic, deliberately different from the envelope's so the two
/// cannot be confused for one another on disk.
const STATE_MAGIC: &[u8; 8] = b"MSWYSYN0";
/// Metadata header: magic, version, reserved, CRC-32, device, clear mark, peer count, generation,
/// row count, coverage record count.
const STATE_HEADER: usize = 52;
/// Envelope header: `magic(8) version(2) reserved(2) device(16) cleared_at(4) clock(4) rows(4)
/// generation(4) coverage(4) reserved(4) crc32(4)`, then the coverage records, then the rows, then
/// the CRC-32 of everything from [`HEADER`] on.
const HEADER: usize = 56;
const CRC_AT: usize = 52;
/// Row record: key length, text length, hits, trials, contributor count, generation.
const ROW_HEADER: usize = 12;
/// Envelope contributor record: device id, the base that device knew, its own total.
const CONTRIBUTOR: usize = 24;
/// Metadata contributor record: device id and one number (a surviving contribution or an amount
/// a clear covered).
const STATE_CONTRIBUTOR: usize = 20;

/// A row's identity: the `(key, text)` pair the loader keeps unique and sorted.
type RowId = (String, String);

fn word(bytes: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(bytes[at..at + 4].try_into().unwrap())
}
fn read_device(bytes: &[u8], at: usize) -> DeviceId {
    let mut id = [0u8; 16];
    id.copy_from_slice(&bytes[at..at + 16]);
    DeviceId(id)
}

/// A stable per-device identity, so two copies of one profile do not mistake each other's
/// rows for a peer's.
///
/// Deliberately *not* a machine name, a host id or a timestamp: a restored backup, a
/// reinstalled host and a cloned VM image can all share those, which is exactly the
/// collision this type has to survive. Callers persist the value beside the sync metadata
/// and mint a fresh one when they create a new local profile. A copy that keeps the
/// original bytes is the same device as far as the protocol can tell; one that mints new
/// bytes is a peer. Anything else would need a shared registry this design deliberately
/// does not have.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct DeviceId([u8; 16]);

impl DeviceId {
    pub fn from_bytes(bytes: [u8; 16]) -> Self {
        Self(bytes)
    }
    pub fn as_bytes(&self) -> &[u8; 16] {
        &self.0
    }
    /// A usable identity has at least two distinct bytes. Rejects the all-zero value a
    /// zero-filled or corrupt file yields and the single-repeated-byte identity, so a
    /// fleet of copies cannot share one identity silently.
    pub fn is_usable(&self) -> bool {
        self.0.iter().any(|&b| b != self.0[0])
    }
}

/// One row of an envelope: a conservative recent-evidence view plus, per device, the
/// running total that device knew and the shared base it knew alongside it.
///
/// Reporting `(base, total)` rather than a bare delta is what makes the merge derivable
/// from the bytes alone: a device that has never seen the row can adopt the same split,
/// and a device that has can tell whether a peer's number is new mass or the base both
/// already hold. `total` is a device's **lifetime** figure, deliberately including what a
/// clear has covered, so a receiver can subtract its own coverage boundary and keep exactly
/// the confirmations made after the clear.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SyncRow {
    pub key: String,
    pub text: String,
    /// Recent hits, already decayed by the source.
    pub hits: u16,
    /// Recent opportunities, already decayed by the source.
    pub trials: u16,
    /// Per-device entries `(device, base, total)`, at least one and at most
    /// [`MAX_CONTRIBUTORS`], sorted by device id. `total` is what that device counted for
    /// the row; `total - base` is what it confirmed beyond the shared base.
    pub contributors: Vec<(DeviceId, u32, u32)>,
    /// The clear generation this row's newest confirmation was made under. A row below a peer's
    /// generation was confirmed before that peer's clear, so the clear covers it.
    pub generation: u32,
}

impl SyncRow {
    /// What the highest single device counted for this row. Confirmations are additive
    /// across devices, so a receiver recomputes the total from the parts instead of
    /// trusting this.
    pub fn total(&self) -> u32 {
        self.contributors
            .iter()
            .fold(0u32, |highest, (_, _, total)| highest.max(*total))
    }
    /// The largest base any device reports: the mass both sides already shared.
    pub fn base(&self) -> u32 {
        self.contributors
            .iter()
            .fold(0u32, |highest, (_, base, _)| highest.max(*base))
    }
}

/// How much of one row a clear removed, per source device.
///
/// `covered[device]` is an amount of that device's confirmations, not a flag on the row: a
/// replica keeps `lifetime[device] - covered[device]`, so the part confirmed after the clear
/// survives. One record per identity is what carries the clear to every replica without
/// comparing two devices' clocks.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClearedRow {
    pub key: String,
    pub text: String,
    /// `(device, amount covered)`, sorted by device id, at most [`MAX_CONTRIBUTORS`].
    pub covered: Vec<(DeviceId, u32)>,
}

/// One device's whole learned state.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SyncExport {
    pub device: DeviceId,
    /// The source's event clock at export: how many confirmations it had ever seen. Not a
    /// time, and never compared with a local clock.
    pub clock: u32,
    /// The source's clear mark: content confirmed before it was cleared there.
    pub cleared_at: u32,
    /// Whether the source has ever published or ingested a synced envelope. Informational: a
    /// receiver decides import vs. attribute from its own peer history, not from this.
    pub published: bool,
    /// The replicated clear generation. A clear bumps it; a peer may only raise it. A peer still
    /// on an older generation is a delayed snapshot and is discarded whole.
    pub generation: u32,
    /// The rows a clear has boundary-marked, each with the amount it covered per source device.
    pub cleared: Vec<ClearedRow>,
    /// Rows ordered by `(key, text)`.
    pub rows: Vec<SyncRow>,
}

/// Why an envelope was refused. Every variant means *nothing was merged*: the local
/// profile and its sync state are left exactly as they were.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SyncError {
    /// Too short for the header, or longer than [`MAX_SYNC_BYTES`].
    TooLarge,
    /// Not [`SYNC_MAGIC`].
    BadMagic,
    /// A version this build does not know. Refused rather than partially read, which is
    /// what makes a future format safe to ship.
    UnsupportedVersion(u16),
    /// The CRC-32 does not cover the payload.
    Checksum,
    /// Structurally sound but impossible content: an unusable or duplicated device id, too
    /// many rows or contributors, a zero total, a total below its own base, an invalid
    /// key/text pair, a clear mark after the clock, or unsorted/duplicated `(key, text)`.
    Invalid,
    /// Folding this envelope in would exceed the row or peer capacity.
    Full,
}

/// What one merge changed, so a caller can log a counter instead of a payload.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MergeOutcome {
    /// Rows this profile did not have at all.
    pub added: usize,
    /// Rows whose count or recent evidence a peer advanced.
    pub updated: usize,
    /// Rows a replicated clear removed here.
    pub removed: usize,
    /// The envelope came from this profile's own device id and was ignored.
    pub ignored: bool,
    /// The envelope predates this device's last clear and was discarded.
    pub cleared: bool,
}

impl SyncExport {
    /// Parse an envelope, refusing anything this build cannot prove it understands.
    /// All-or-nothing: a caller that gets `Err` keeps using its profile unchanged.
    pub fn decode(bytes: &[u8]) -> Result<Self, SyncError> {
        if bytes.len() < HEADER || bytes.len() > MAX_SYNC_BYTES {
            return Err(SyncError::TooLarge);
        }
        if &bytes[..8] != SYNC_MAGIC {
            return Err(SyncError::BadMagic);
        }
        let version = u16::from_le_bytes(bytes[8..10].try_into().unwrap());
        if version != SYNC_VERSION {
            return Err(SyncError::UnsupportedVersion(version));
        }
        if word(bytes, CRC_AT) != crate::dictionary::crc32(&bytes[HEADER..]) {
            return Err(SyncError::Checksum);
        }
        let device = read_device(bytes, 12);
        if !device.is_usable() {
            return Err(SyncError::Invalid);
        }
        let cleared_at = word(bytes, 28);
        let clock = word(bytes, 32);
        if clock < cleared_at {
            return Err(SyncError::Invalid);
        }
        let count = word(bytes, 36) as usize;
        let generation = word(bytes, 40);
        let tombstones = word(bytes, 44) as usize;
        let flags = word(bytes, 48);
        if flags > 1 {
            return Err(SyncError::Invalid);
        }
        if count > MAX_PROFILE_RECORDS || tombstones > MAX_PROFILE_RECORDS {
            return Err(SyncError::TooLarge);
        }
        let mut at = HEADER;
        let mut cleared: Vec<ClearedRow> = Vec::with_capacity(tombstones.min(1024));
        for _ in 0..tombstones {
            let header = bytes.get(at..at + 8).ok_or(SyncError::TooLarge)?;
            let key_len = u16::from_le_bytes(header[0..2].try_into().unwrap()) as usize;
            let text_len = u16::from_le_bytes(header[2..4].try_into().unwrap()) as usize;
            let devices = u16::from_le_bytes(header[4..6].try_into().unwrap()) as usize;
            // An empty list is legal and meaningful: the clear removed only the row's shared
            // base, which needs no device named.
            if devices > MAX_CONTRIBUTORS {
                return Err(SyncError::Invalid);
            }
            at += 8;
            let key = std::str::from_utf8(bytes.get(at..at + key_len).ok_or(SyncError::TooLarge)?)
                .map_err(|_| SyncError::Invalid)?
                .to_owned();
            at += key_len;
            let text =
                std::str::from_utf8(bytes.get(at..at + text_len).ok_or(SyncError::TooLarge)?)
                    .map_err(|_| SyncError::Invalid)?
                    .to_owned();
            at += text_len;
            if !valid(&key, &text) {
                return Err(SyncError::Invalid);
            }
            if cleared.last().is_some_and(|t: &ClearedRow| {
                (t.key.as_str(), t.text.as_str()) >= (key.as_str(), text.as_str())
            }) {
                return Err(SyncError::Invalid);
            }
            let mut covered: Vec<(DeviceId, u32)> = Vec::with_capacity(devices);
            for _ in 0..devices {
                let record = bytes
                    .get(at..at + STATE_CONTRIBUTOR)
                    .ok_or(SyncError::TooLarge)?;
                at += STATE_CONTRIBUTOR;
                let id = read_device(record, 0);
                let amount = word(record, 16);
                // A coverage entry is evidence only if it names a real device and removes
                // something; a duplicate id would make the boundary ambiguous.
                if amount == 0 || !id.is_usable() || covered.iter().any(|(held, _)| *held == id) {
                    return Err(SyncError::Invalid);
                }
                covered.push((id, amount));
            }
            covered.sort_unstable_by_key(|(id, _)| *id);
            cleared.push(ClearedRow { key, text, covered });
        }
        let mut rows: Vec<SyncRow> = Vec::with_capacity(count.min(1024));
        for _ in 0..count {
            let header = bytes.get(at..at + ROW_HEADER).ok_or(SyncError::TooLarge)?;
            let key_len = u16::from_le_bytes(header[0..2].try_into().unwrap()) as usize;
            let text_len = u16::from_le_bytes(header[2..4].try_into().unwrap()) as usize;
            let hits = u16::from_le_bytes(header[4..6].try_into().unwrap());
            let trials = u16::from_le_bytes(header[6..8].try_into().unwrap());
            let contributors = u16::from_le_bytes(header[8..10].try_into().unwrap()) as usize;
            if key_len > MAX_SYNC_KEY_BYTES
                || text_len > MAX_SYNC_TEXT_BYTES
                || !(1..=MAX_CONTRIBUTORS).contains(&contributors)
                || hits > trials
            {
                return Err(SyncError::Invalid);
            }
            at += ROW_HEADER;
            let key = std::str::from_utf8(bytes.get(at..at + key_len).ok_or(SyncError::TooLarge)?)
                .map_err(|_| SyncError::Invalid)?
                .to_owned();
            at += key_len;
            let text =
                std::str::from_utf8(bytes.get(at..at + text_len).ok_or(SyncError::TooLarge)?)
                    .map_err(|_| SyncError::Invalid)?
                    .to_owned();
            at += text_len;
            if !valid(&key, &text) || key != key.to_ascii_lowercase() {
                return Err(SyncError::Invalid);
            }
            let mut list: Vec<(DeviceId, u32, u32)> = Vec::with_capacity(contributors);
            for _ in 0..contributors {
                let record = bytes.get(at..at + CONTRIBUTOR).ok_or(SyncError::TooLarge)?;
                at += CONTRIBUTOR;
                let id = read_device(record, 0);
                let base = word(record, 16);
                let total = word(record, 20);
                // A duplicated entry is corruption; a total below its own base or at zero
                // cannot describe a row; an unusable id is not a device. This build refuses
                // all three rather than guess which half is meant.
                if total == 0
                    || base > total
                    || !id.is_usable()
                    || list.iter().any(|(held, _, _)| *held == id)
                {
                    return Err(SyncError::Invalid);
                }
                list.push((id, base, total));
            }
            list.sort_unstable_by_key(|(id, _, _)| *id);
            // Row order is the profile's own order, so a decoder can reject a payload that
            // could never be written back.
            if rows.last().is_some_and(|r: &SyncRow| {
                (r.key.as_str(), r.text.as_str()) >= (key.as_str(), text.as_str())
            }) {
                return Err(SyncError::Invalid);
            }
            rows.push(SyncRow {
                key,
                text,
                hits,
                trials,
                contributors: list,
                generation: u32::from(u16::from_le_bytes(header[10..12].try_into().unwrap())),
            });
        }
        if at != bytes.len() {
            return Err(SyncError::TooLarge);
        }
        Ok(Self {
            device,
            clock,
            cleared_at,
            generation,
            cleared,
            published: flags == 1,
            rows,
        })
    }

    /// The wire form. Deterministic: the same export always produces the same bytes, so a
    /// worker can skip an upload whose content has not changed.
    pub fn encode(&self) -> Vec<u8> {
        let mut out = Vec::with_capacity(
            HEADER
                + self.rows.len() * ROW_HEADER
                + self
                    .rows
                    .iter()
                    .map(|r| r.key.len() + r.text.len() + r.contributors.len() * CONTRIBUTOR)
                    .sum::<usize>(),
        );
        out.extend_from_slice(SYNC_MAGIC);
        out.extend_from_slice(&SYNC_VERSION.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&self.device.0);
        out.extend_from_slice(&self.cleared_at.to_le_bytes());
        out.extend_from_slice(&self.clock.to_le_bytes());
        out.extend_from_slice(&(self.rows.len() as u32).to_le_bytes());
        out.extend_from_slice(&self.generation.to_le_bytes());
        out.extend_from_slice(&(self.cleared.len() as u32).to_le_bytes());
        out.extend_from_slice(&u32::from(self.published).to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes()); // CRC-32, filled in below
        for tomb in &self.cleared {
            out.extend_from_slice(&(tomb.key.len() as u16).to_le_bytes());
            out.extend_from_slice(&(tomb.text.len() as u16).to_le_bytes());
            out.extend_from_slice(&(tomb.covered.len() as u16).to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(tomb.key.as_bytes());
            out.extend_from_slice(tomb.text.as_bytes());
            for (device, amount) in &tomb.covered {
                out.extend_from_slice(&device.0);
                out.extend_from_slice(&amount.to_le_bytes());
            }
        }
        for row in &self.rows {
            out.extend_from_slice(&(row.key.len() as u16).to_le_bytes());
            out.extend_from_slice(&(row.text.len() as u16).to_le_bytes());
            out.extend_from_slice(&row.hits.to_le_bytes());
            out.extend_from_slice(&row.trials.to_le_bytes());
            out.extend_from_slice(&(row.contributors.len() as u16).to_le_bytes());
            out.extend_from_slice(&(row.generation.min(u16::MAX as u32) as u16).to_le_bytes());
            out.extend_from_slice(row.key.as_bytes());
            out.extend_from_slice(row.text.as_bytes());
            for (device, base, total) in &row.contributors {
                out.extend_from_slice(&device.0);
                out.extend_from_slice(&base.to_le_bytes());
                out.extend_from_slice(&total.to_le_bytes());
            }
        }
        let checksum = crate::dictionary::crc32(&out[HEADER..]);
        out[CRC_AT..CRC_AT + 4].copy_from_slice(&checksum.to_le_bytes());
        out
    }
}

/// What one peer row means for this device once this device's clear boundary is applied: the
/// base it establishes and each device's **lifetime** contribution, which is what gets stored.
/// Nothing here is written until the capacity pre-check has passed, so the check and the apply
/// pass cannot disagree about a total.
struct Fold {
    base: u32,
    own: u32,
    deltas: BTreeMap<DeviceId, u32>,
}

impl Fold {
    /// The count this row would hold here: the base plus every contribution above the boundary.
    fn total(&self, state: &SyncState, id: &RowId) -> u32 {
        let own = self.own.saturating_sub(state.covered_of(id, state.device));
        self.deltas
            .iter()
            .fold(self.base.saturating_add(own), |sum, (device, lifetime)| {
                sum.saturating_add(lifetime.saturating_sub(state.covered_of(id, *device)))
            })
    }
}

/// This device's view of how its profile's counts decompose.
///
/// For every row it tracks,
///
/// ```text
/// count = base + Σ_device (lifetime[device] - covered[device])
/// ```
///
/// where `base` is the mass both devices already shared, `lifetime[device]` is everything that
/// device has ever confirmed for the row *including* what a clear has removed, and
/// `covered[device]` is how much of it the clear removed. Splitting it that way is what makes a
/// clear a boundary on **contributions** instead of on rows:
///
/// * A confirmation made after the clear simply raises `lifetime`, so it survives — whether it
///   is this device re-learning a word it just cleared, or a peer's offline confirmation of a
///   word that was already shared.
/// * A clear only ever raises `covered`, so applying the same one twice is a no-op, and a
///   delayed pre-clear snapshot cannot resurrect anything: its figures are at or below the line.
/// * Both numbers belong to a single device, so no two devices' clocks are ever compared.
///
/// Ordinary local learning raises the profile's `count` without touching this state; the next
/// merge attributes the difference to `own`, which is what keeps the split exact across a
/// session that never syncs.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SyncState {
    device: DeviceId,
    /// This device's event clock when the user last cleared. Zero means never.
    cleared_at: u32,
    /// The peers this device has ingested an envelope from. The first envelope from a peer may
    /// describe history the two already share, so its rows merge as a base; every later envelope
    /// from that same peer describes confirmations made since, so its rows are attributed and sum.
    /// Deciding this from a row's own attribution instead was the original bug: a brand-new row
    /// has none, so two devices that both confirmed a new word took the import path and lost one.
    peers: BTreeSet<DeviceId>,
    /// The replicated clear generation. A clear bumps it; a peer may only raise it.
    generation: u32,
    /// Row identity to the mass both sides already shared when they first met. Zeroed once a
    /// clear covers the row: the base described mass the user removed.
    base: BTreeMap<RowId, u32>,
    /// Row identity to what this device has confirmed for it, counting what a clear removed.
    own: BTreeMap<RowId, u32>,
    /// Row identity to what each peer has confirmed beyond the base, counting what a clear removed.
    deltas: BTreeMap<RowId, BTreeMap<DeviceId, u32>>,
    /// Row identity to how much of each source device's confirmations a clear removed. Replicated,
    /// so one clear removes the same learning everywhere it has reached.
    covered: BTreeMap<RowId, BTreeMap<DeviceId, u32>>,
    /// Row identities a clear has named, whether or not any device's amount was above zero. A
    /// named row has had its shared base removed even when no device's share was, which is why
    /// presence here — not the size of an amount — is what retires the base.
    cleared_ids: BTreeSet<RowId>,
}

impl SyncState {
    pub fn new(device: DeviceId) -> Self {
        Self {
            device,
            cleared_at: 0,
            peers: BTreeSet::new(),
            generation: 0,
            base: BTreeMap::new(),
            own: BTreeMap::new(),
            deltas: BTreeMap::new(),
            covered: BTreeMap::new(),
            cleared_ids: BTreeSet::new(),
        }
    }
    pub fn device(&self) -> DeviceId {
        self.device
    }
    /// This device's event clock when the user last cleared, or zero for never.
    pub fn cleared_at(&self) -> u32 {
        self.cleared_at
    }
    /// The replicated clear generation. Zero until the first clear anywhere in the set.
    pub fn generation(&self) -> u32 {
        self.generation
    }
    /// How many peers this device has ingested an envelope from.
    ///
    /// Informational, and the only question about peers the core answers: whether the pair is
    /// still in the initial-import case is decided from this set, and a transport can log it to
    /// see whether a device has ever completed a sync. It is **not** an upload receipt — nothing
    /// in this metadata is; see the module note on what confirms an upload.
    pub fn peers_count(&self) -> usize {
        self.peers.len()
    }
    /// Rows whose count this metadata currently splits.
    pub fn tracked_rows(&self) -> usize {
        self.base
            .keys()
            .chain(self.own.keys())
            .chain(self.deltas.keys())
            .chain(self.covered.keys())
            .chain(self.cleared_ids.iter())
            .collect::<BTreeSet<_>>()
            .len()
    }
    /// Whether a clear has named this row, so its shared base is gone and its figures are measured
    /// against the boundary alone.
    fn is_cleared(&self, id: &RowId) -> bool {
        self.cleared_ids.contains(id)
    }
    /// Drop the split of one row and mark it cleared. The `covered_id` entry stays, so a replayed
    /// clear remains a no-op rather than removing confirmations made after it.
    fn forget_split(&mut self, id: &RowId) {
        self.base.remove(id);
        self.own.remove(id);
        self.deltas.remove(id);
        self.cleared_ids.insert(id.clone());
    }
    fn base_of(&self, id: &RowId) -> u32 {
        self.base.get(id).copied().unwrap_or(0)
    }
    fn own_of(&self, id: &RowId) -> u32 {
        self.own.get(id).copied().unwrap_or(0)
    }
    fn covered_of(&self, id: &RowId, device: DeviceId) -> u32 {
        self.covered
            .get(id)
            .and_then(|devices| devices.get(&device))
            .copied()
            .unwrap_or(0)
    }
    /// This device's lifetime confirmations for the row, counting what a clear removed.
    ///
    /// Derived from the profile so ordinary local learning needs no sync hook: the invariant is
    /// `count = base + Σ(lifetime − covered)`, so solving it for this device's term gives
    /// `lifetime = count − base + covered[self] − Σ_peers(lifetime − covered)`. The stored `own`
    /// is a floor, because a restored backup can come back lower than what a peer already saw.
    fn own_lifetime(&self, profile: &Profile, id: &RowId) -> u32 {
        let count = profile
            .row_state(&id.0, &id.1)
            .map_or(0, |(count, _, _, _)| count);
        let base = if self.is_cleared(id) {
            0
        } else {
            self.base_of(id)
        };
        let peers = self.deltas.get(id).map_or(0, |devices| {
            devices.iter().fold(0u32, |sum, (device, lifetime)| {
                sum.saturating_add(lifetime.saturating_sub(self.covered_of(id, *device)))
            })
        });
        let derived = count
            .saturating_sub(base)
            .saturating_add(self.covered_of(id, self.device))
            .saturating_sub(peers);
        self.own_of(id).max(derived)
    }
    /// Everything this metadata attributes to each device for one row, counting what a clear has
    /// already removed. This is the figure the envelope publishes, so a replica can subtract the
    /// same boundary off and keep exactly the post-clear confirmations.
    fn lifetimes(&self, profile: &Profile, id: &RowId) -> BTreeMap<DeviceId, u32> {
        let mut lifetime = self.deltas.get(id).cloned().unwrap_or_default();
        let own = self.own_lifetime(profile, id);
        lifetime.insert(self.device, own);
        lifetime.retain(|_, amount| *amount > 0);
        lifetime
    }
    /// The count the stored maps alone say the row holds, boundary applied.
    ///
    /// Deliberately independent of the profile's own count: a clear rewrites this state and the
    /// profile in that order, so re-reading the profile's not-yet-reduced figure would subtract
    /// the boundary twice.
    fn total_from_maps(&self, id: &RowId) -> u32 {
        let base = if self.is_cleared(id) {
            0
        } else {
            self.base_of(id)
        };
        let own = self
            .own_of(id)
            .saturating_sub(self.covered_of(id, self.device));
        self.deltas.get(id).map_or_else(
            || base.saturating_add(own),
            |devices| {
                devices
                    .iter()
                    .fold(base.saturating_add(own), |sum, (device, lifetime)| {
                        sum.saturating_add(lifetime.saturating_sub(self.covered_of(id, *device)))
                    })
            },
        )
    }

    /// Raise one row's clear boundary and bring the profile's count down to what survives.
    ///
    /// `add` is a per-source amount that only ever rises; everything above it is a confirmation
    /// made after the clear and stays. Returns how many rows the boundary removed outright.
    fn apply_coverage(
        &mut self,
        profile: &mut Profile,
        id: &RowId,
        add: &BTreeMap<DeviceId, u32>,
    ) -> Result<usize, SyncError> {
        // Absorb whatever this device has confirmed since the split was last written, and do it
        // *before* the boundary moves: `own_lifetime` reads the profile's count, which still nets
        // out the boundary in force. Doing it afterwards would subtract the new coverage twice.
        let lifetime = self.own_lifetime(profile, id);
        if lifetime == 0 {
            self.own.remove(id);
        } else {
            self.own.insert(id.clone(), lifetime);
        }
        self.cleared_ids.insert(id.clone());
        let mut covered = self.covered.remove(id).unwrap_or_default();
        for (device, amount) in add {
            let slot = covered.entry(*device).or_insert(0);
            *slot = (*slot).max(*amount);
        }
        if covered.len() > MAX_CONTRIBUTORS {
            return Err(SyncError::Invalid);
        }
        // The shared base described mass the user has just removed, so it is retired and never
        // restored — naming the row is enough, even when it names no device amount.
        self.base.remove(id);
        if covered.is_empty() {
            self.covered.remove(id);
        } else {
            self.covered.insert(id.clone(), covered);
        }
        // The profile has to agree with the boundary: the covered confirmations leave the row's
        // count here, so the next export publishes the lifetime and a replica subtracts the same
        // boundary back off. Leaving the count alone would resurrect what the user cleared.
        let Some((count, hits, trials, epoch)) = profile.row_state(&id.0, &id.1) else {
            return Ok(0);
        };
        let total = self.total_from_maps(id);
        if total == 0 {
            self.forget_split(id);
            return Ok(usize::from(profile.remove_row(&id.0, &id.1)));
        }
        if total < count {
            profile.set_row_state(
                &id.0,
                &id.1,
                RowState {
                    count: total,
                    hits,
                    trials,
                    epoch,
                },
            );
        }
        Ok(0)
    }

    /// Start a new local learning history without issuing a replicated clear. The old
    /// source's published confirmations remain on the server. Carry its replicated
    /// boundaries, but give the new profile and its local clear mark a fresh clock.
    pub fn reset_local_source(
        &mut self,
        profile: &mut Profile,
        device: DeviceId,
    ) -> Result<(), SyncError> {
        if !device.is_usable() || device == self.device || self.peers.contains(&device) {
            return Err(SyncError::Invalid);
        }
        let mut next = Self::new(device);
        next.peers.insert(self.device);
        next.generation = self.generation;
        next.cleared_ids = std::mem::take(&mut self.cleared_ids);
        next.covered = std::mem::take(&mut self.covered);
        *profile = Profile::default();
        *self = next;
        Ok(())
    }

    /// Record the "clear learning" the hosts already offer.
    ///
    /// Empties the profile in place and moves every boundary it knows, because the counts it
    /// explained are gone. The event clock keeps climbing — `record` does that by itself, and
    /// reusing a cleared number would let a stale peer look fresh — and its current value becomes
    /// the clear mark, so an envelope that predates it is recognised as such.
    pub fn clear(&mut self, profile: &mut Profile) {
        self.clear_covering(profile, &[]);
    }

    /// Record a clear that also covers rows the remote already publishes but this device never
    /// downloaded.
    ///
    /// This is the transport's half of the contract: before treating a clear as complete, fetch
    /// what the remote publishes and pass those rows here, so the generated boundary names them
    /// too. Without it a row another device uploaded can only be removed by that device learning
    /// about the clear; with it, one clear removes the same learning everywhere, immediately.
    pub fn clear_covering(&mut self, profile: &mut Profile, published: &[SyncRow]) {
        profile.advance_clock();
        self.cleared_at = profile.event_clock();
        self.generation = self.generation.saturating_add(1);
        // Every row this device can name: its own, its attribution, anything an earlier clear
        // already bounded, and everything the remote publishes.
        let mut ids: BTreeSet<RowId> = self
            .base
            .keys()
            .chain(self.own.keys())
            .chain(self.deltas.keys())
            .chain(self.covered.keys())
            .chain(self.cleared_ids.iter())
            .cloned()
            .collect();
        for (key, text, _, _) in profile.row_states() {
            ids.insert((key.to_owned(), text.to_owned()));
        }
        for row in published {
            ids.insert((row.key.clone(), row.text.clone()));
        }
        for id in ids {
            // The boundary covers exactly the lifetimes known at this instant. A record this
            // device never downloaded is named by the remote's published figures instead, or only
            // its owner could ever remove it.
            let mut add = self.lifetimes(profile, &id);
            add.remove(&self.device);
            for row in published
                .iter()
                .filter(|r| (r.key.as_str(), r.text.as_str()) == (id.0.as_str(), id.1.as_str()))
            {
                for (device, base, total) in &row.contributors {
                    if *device == self.device {
                        continue;
                    }
                    let slot = add.entry(*device).or_insert(0);
                    *slot = (*slot).max(total.saturating_sub(*base));
                }
            }
            if let Some(local) = self.lifetimes(profile, &id).get(&self.device) {
                add.insert(self.device, *local);
            }
            add.retain(|_, amount| *amount > 0);
            // A refused bound cannot be reported through this infallible entry point, so keep the
            // local result: the profile is emptied below either way and the boundary is what the
            // next envelope carries. `MAX_CONTRIBUTORS` is far above any real device set.
            let _ = self.apply_coverage(profile, &id, &add);
        }
        profile.clear_rows();
    }

    /// Finish an offline clear once the transport can finally read what the remote publishes.
    ///
    /// The card's third case turns on this: the clear happens while disconnected, the profile is
    /// persisted, the user confirms something new, and only then does the network come back. That
    /// new confirmation postdates the clear and must survive, so this call raises the boundary
    /// only for what the remote published *before* it saw the clear — never for this device's own
    /// contribution, and never for a peer's post-clear work. It keeps the same generation, because
    /// it is the *same* clear being completed rather than a second one.
    ///
    /// # Which published content the clear covers
    ///
    /// A peer's row carries the generation its newest confirmation was made under, which is
    /// exactly the causal marker needed to tell "history this clear already removed" from "work
    /// done after it":
    ///
    /// * `row.generation < self.generation` — the row predates this clear, so the peer had not
    ///   seen it yet and everything the row reports is content the user cleared. Covered.
    /// * `row.generation >= self.generation` — the peer has already applied this clear, so
    ///   whatever stands above the boundary is work it did *afterwards*. Left alone.
    ///
    /// That second rule is what makes the reconnect safe to retry. An upload whose acknowledgement
    /// was lost is re-driven by reading the remote again, and by then that remote is on this
    /// generation: re-deriving the boundary from its fresh figures would swallow the confirmation
    /// the peer made after the clear, which is the defect this rule fixes. The boundary recorded
    /// when the clear was issued is therefore what a retry recovers, not a boundary recomputed
    /// from whatever the remote happens to hold now.
    ///
    /// Rows are applied even when every device's amount comes out at zero: a row whose entire
    /// mass is the shared base has nothing to name per device, yet that base is exactly what the
    /// user removed, so naming the row is what retires it.
    ///
    /// Idempotent: it only ever raises a boundary, so a transport that retries after a failure
    /// completes the pending clear instead of losing it. A no-op before any clear has happened.
    pub fn extend_clear(&mut self, profile: &mut Profile, published: &[SyncRow]) {
        if self.generation == 0 {
            return;
        }
        let ids: BTreeSet<RowId> = published
            .iter()
            .map(|row| (row.key.clone(), row.text.clone()))
            .collect();
        for id in ids {
            let rows: Vec<&SyncRow> = published
                .iter()
                .filter(|r| (r.key.as_str(), r.text.as_str()) == (id.0.as_str(), id.1.as_str()))
                .collect();
            if rows.iter().all(|row| row.generation >= self.generation) {
                // The remote has already seen this clear, so it is reporting what it confirmed
                // afterwards. Covering that would erase the very work the clear must preserve.
                continue;
            }
            let mut add: BTreeMap<DeviceId, u32> = BTreeMap::new();
            for row in rows {
                for (device, base, total) in &row.contributors {
                    if *device == self.device {
                        continue;
                    }
                    let slot = add.entry(*device).or_insert(0);
                    *slot = (*slot).max(total.saturating_sub(*base));
                }
            }
            add.retain(|_, amount| *amount > 0);
            let _ = self.apply_coverage(profile, &id, &add);
        }
    }

    /// What one peer row means for this device, with nothing written: the base it establishes and
    /// every device's lifetime contribution. The profile's own count is not consulted for the
    /// total, so the capacity pre-check and the apply pass cannot disagree.
    fn fold_row(&self, profile: &Profile, peer: DeviceId, row: &SyncRow) -> Fold {
        let id = (row.key.clone(), row.text.clone());
        let count = profile
            .row_state(&row.key, &row.text)
            .map_or(0, |(count, _, _, _)| count);
        let clearing = self.is_cleared(&id);
        let old_base = self.base_of(&id);
        let local_own = self.own_lifetime(profile, &id);
        // A peer's figure for *this* device is this device's own history seen from the other side.
        // When an envelope carries one, the row is already attributable even if this device never
        // recorded it — for instance because the row was learned here and only ever read back out
        // of a peer. It is a lifetime figure, so the boundary is subtracted below like any other.
        let named = row
            .contributors
            .iter()
            .find(|(device, _, _)| *device == self.device)
            .map_or(0, |(_, base, total)| total.saturating_sub(*base));
        // Whether sync has ever run decides import vs. attribute — a property of the set, not of
        // the row. A word both devices first confirm *after* sync was turned on is attributed and
        // sums (1 + 2 = 3); only two profiles that have never talked merge their rows as a base.
        let synced = self.peers.contains(&peer)
            || old_base != 0
            || self.own_of(&id) != 0
            || self.deltas.contains_key(&id)
            || count == 0
            || clearing;
        let (own, base) = if !synced && named == 0 && count > 0 {
            // Initial import: two totals for one row, with no way to tell how much they overlap.
            // The base is the smaller of the two — what both certainly share — and the excess
            // stays this device's own, so a third device meeting either envelope learns the same
            // base and the same excess. Taking the larger would swallow one side's confirmations
            // into the base and lose them on a later exchange.
            let base = count.min(row.total());
            (count.saturating_sub(base), base)
        } else {
            (
                local_own,
                if clearing {
                    0
                } else {
                    old_base.max(row.base())
                },
            )
        };
        // Each device's share of the row, measured against this receiver's base — which is zero
        // once a clear has retired it, so the figure becomes that device's full lifetime and the
        // boundary below can subtract from it directly.
        let growth = base.saturating_sub(old_base);
        let mut deltas: BTreeMap<DeviceId, u32> = BTreeMap::new();
        for (device, _base_at_source, total) in &row.contributors {
            if *device == self.device {
                continue;
            }
            deltas.insert(*device, total.saturating_sub(base));
        }
        if let Some(held) = self.deltas.get(&id) {
            // A share this device already holds was measured against the old base, so raising the
            // base re-expresses it against the new one. Without this, mass that moved into the
            // base would be counted a second time. Devices this envelope does not mention keep
            // what they already contributed.
            for (device, lifetime) in held {
                if *device == self.device {
                    continue;
                }
                let reexpressed = lifetime.saturating_sub(growth);
                let slot = deltas.entry(*device).or_insert(0);
                *slot = (*slot).max(reexpressed);
            }
        }
        deltas.retain(|_, lifetime| *lifetime > 0);
        // What the peer believes *this* device holds raises its own share, never a separate block:
        // it is the same mass seen from the other side.
        let own = own.max(named);
        Fold { base, own, deltas }
    }

    /// Fold one peer envelope into `profile` and this state.
    ///
    /// Deterministic, idempotent and commutative over a set of peers: applying one envelope
    /// twice changes nothing, and two devices that exchange the same envelopes end with equal
    /// rows. The local event clock and every surviving row's `sequence` are untouched, so a
    /// merge cannot make decayed evidence look fresh nor reorder what the device already knew.
    ///
    /// An envelope carrying this profile's own device id is ignored: that is an echo of an
    /// earlier upload, not a peer.
    ///
    /// **A refusal is total.** `Err` means neither the profile nor this metadata changed by one
    /// byte, which the C ABI and the transport both promise. The merge runs against private
    /// copies and the results are written back only on success, because the work is not a single
    /// step: adopting a replicated clear already removes rows from the profile, and the capacity
    /// check can only be answered after those removals. Rejecting the envelope then has to undo
    /// them too, and an undo written by hand is exactly the kind of second implementation that
    /// drifts. A rejected envelope is rare — one that would overrun [`MAX_PROFILE_RECORDS`] — so
    /// the copies cost nothing on the path that matters.
    pub fn merge(
        &mut self,
        profile: &mut Profile,
        peer: &SyncExport,
    ) -> Result<MergeOutcome, SyncError> {
        let mut staged_state = self.clone();
        let mut staged_profile = profile.clone();
        let outcome = staged_state.merge_in_place(&mut staged_profile, peer)?;
        *profile = staged_profile;
        *self = staged_state;
        Ok(outcome)
    }

    /// The merge itself, free to mutate as it goes: [`SyncState::merge`] makes it transactional.
    fn merge_in_place(
        &mut self,
        profile: &mut Profile,
        peer: &SyncExport,
    ) -> Result<MergeOutcome, SyncError> {
        let mut outcome = MergeOutcome::default();
        if peer.device == self.device {
            outcome.ignored = true;
            return Ok(outcome);
        }
        if !peer.device.is_usable() || peer.clock < peer.cleared_at {
            return Err(SyncError::Invalid);
        }
        if self.peers.len() >= MAX_PEERS && !self.peers.contains(&peer.device) {
            return Err(SyncError::Full);
        }
        // Two fresh installs still need to remember their first exchange. A device with
        // no local history can also relay another device's clear; fold that normally.
        if peer.clock == 0
            && peer.generation == 0
            && peer.rows.is_empty()
            && peer.cleared.is_empty()
        {
            self.peers.insert(peer.device);
            return Ok(outcome);
        }
        // A clear is replicated. A peer on a lower generation is a delayed snapshot and is
        // discarded whole, which is what makes replaying a pre-clear envelope a no-op. A peer on
        // the same or a higher one has boundaries this device must adopt.
        if peer.generation < self.generation {
            outcome.cleared = true;
            return Ok(outcome);
        }
        if peer.generation > self.generation {
            self.generation = peer.generation;
            outcome.cleared = true;
        } else if peer.generation != 0 || self.cleared_at != 0 {
            outcome.cleared = true;
        }
        // Adopt each replicated boundary and keep only what stands above it. Re-adopting the same
        // one changes nothing, and a confirmation made after the clear — a re-learned word, or a
        // shared word a peer confirmed while offline — sits above the line and survives.
        for tomb in &peer.cleared {
            let id = (tomb.key.clone(), tomb.text.clone());
            let add: BTreeMap<DeviceId, u32> = tomb.covered.iter().copied().collect();
            outcome.removed += self.apply_coverage(profile, &id, &add)?;
        }
        // A profile with no clock has nothing to date an imported row against; give it one so
        // the rows stay loadable (`0 < sequence <= profile.sequence`).
        if profile.event_clock() == 0 && !peer.rows.is_empty() {
            profile.advance_clock();
        }
        // Everything is computed before anything is written, so a refusal is total.
        let folds: Vec<(&SyncRow, Fold)> = peer
            .rows
            .iter()
            .map(|row| {
                let fold = self.fold_row(profile, peer.device, row);
                (row, fold)
            })
            .collect();
        let additions = folds
            .iter()
            .filter(|(row, fold)| {
                let id = (row.key.clone(), row.text.clone());
                profile.row_state(&row.key, &row.text).is_none() && fold.total(self, &id) > 0
            })
            .count();
        if profile.entry_count() + additions > MAX_PROFILE_RECORDS {
            return Err(SyncError::Full);
        }
        for (_, fold) in &folds {
            if fold.deltas.len() > MAX_CONTRIBUTORS {
                return Err(SyncError::Invalid);
            }
        }
        let now = profile.event_clock();
        let epoch = now / 256;
        for (row, fold) in folds {
            let id = (row.key.clone(), row.text.clone());
            let local = profile.row_state(&row.key, &row.text);
            // The row's count comes from the fold itself, with the boundary in force already
            // applied, so it cannot drift from what the profile wrote above it.
            let total = fold.total(self, &id);
            self.base.remove(&id);
            if fold.base != 0 {
                self.base.insert(id.clone(), fold.base);
            }
            if fold.own == 0 {
                self.own.remove(&id);
            } else {
                self.own.insert(id.clone(), fold.own);
            }
            if fold.deltas.is_empty() {
                self.deltas.remove(&id);
            } else {
                self.deltas.insert(id.clone(), fold.deltas);
            }
            let clearing = self.is_cleared(&id);
            match local {
                // A cleared row whose every contributor stands at or below the boundary is not
                // resurrected: the whole point of the clear is that this content is gone here.
                _ if clearing && total == 0 => {
                    if profile.remove_row(&row.key, &row.text) {
                        self.forget_split(&id);
                        outcome.removed += 1;
                    }
                }
                None => {
                    if total == 0 {
                        continue;
                    }
                    let state = RowState {
                        count: total,
                        hits: row.hits,
                        trials: row.trials,
                        epoch,
                    };
                    if profile.insert_row(&row.key, &row.text, state, now) {
                        outcome.added += 1;
                    }
                }
                Some((count, hits, trials, row_epoch)) => {
                    // Conservative in both directions: a peer may prove more confirmations,
                    // but may never add recent evidence this device did not already have. The
                    // row keeps the epoch its evidence was measured against.
                    let merged = (count.max(total), hits.min(row.hits), trials.max(row.trials));
                    if merged != (count, hits, trials)
                        && profile.set_row_state(
                            &row.key,
                            &row.text,
                            RowState {
                                count: merged.0,
                                hits: merged.1,
                                trials: merged.2,
                                epoch: row_epoch,
                            },
                        )
                    {
                        outcome.updated += 1;
                    }
                }
            }
        }
        // This peer is known from now on, so its later envelopes are attributed rather than
        // merged as shared history.
        self.peers.insert(peer.device);

        Ok(outcome)
    }
}

impl SyncState {
    /// Serialize this device's sync metadata, so a worker can persist it beside the profile.
    ///
    /// Deterministic, checksummed and versioned on its own magic (`MSWYSYN0`): the profile
    /// format is untouched, an older build can still read and write the profile, and a
    /// damaged or truncated metadata file can be discarded without touching the counts it
    /// used to explain.
    pub fn encode(&self) -> Vec<u8> {
        let mut out = Vec::new();
        out.extend_from_slice(STATE_MAGIC);
        out.extend_from_slice(&SYNC_VERSION.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes()); // CRC-32, filled in below
        out.extend_from_slice(&self.device.0);
        out.extend_from_slice(&self.cleared_at.to_le_bytes());
        // The peer *count*, not "has any peer": the decoder walks this section by length, so a
        // one-bit answer left a set of two or more peers undecodable — the metadata was still
        // written, and every restart then silently dropped it.
        out.extend_from_slice(&(self.peers.len() as u32).to_le_bytes());
        out.extend_from_slice(&self.generation.to_le_bytes());
        // One record per row that has a split, so the maps cannot disagree about which rows exist.
        let ids: BTreeSet<&RowId> = self
            .base
            .keys()
            .chain(self.own.keys())
            .chain(self.deltas.keys())
            .collect();
        // The clear section is written below for the union of the two maps, so its count is the
        // union's size rather than one map's.
        let cleared: BTreeSet<&RowId> =
            self.cleared_ids.iter().chain(self.covered.keys()).collect();
        out.extend_from_slice(&(ids.len() as u32).to_le_bytes());
        out.extend_from_slice(&(cleared.len() as u32).to_le_bytes());
        for peer in &self.peers {
            out.extend_from_slice(&peer.0);
        }
        for id in &ids {
            out.extend_from_slice(&(id.0.len() as u16).to_le_bytes());
            out.extend_from_slice(&(id.1.len() as u16).to_le_bytes());
            out.extend_from_slice(&self.base_of(id).to_le_bytes());
            out.extend_from_slice(&self.own_of(id).to_le_bytes());
            // Entries whose contribution is zero are not written: they carry no evidence, and
            // dropping them keeps the round trip exact.
            let deltas: BTreeMap<DeviceId, u32> = self
                .deltas
                .get(*id)
                .map(|devices| {
                    devices
                        .iter()
                        .filter(|(_, delta)| **delta > 0)
                        .map(|(d, n)| (*d, *n))
                        .collect()
                })
                .unwrap_or_default();
            out.extend_from_slice(&(deltas.len() as u16).to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(id.0.as_bytes());
            out.extend_from_slice(id.1.as_bytes());
            for (device, delta) in &deltas {
                out.extend_from_slice(&device.0);
                out.extend_from_slice(&delta.to_le_bytes());
            }
        }
        // The clear boundary travels in its own section, one record per row that any clear has
        // named, including rows whose split is now empty and rows whose only mass was the shared
        // base. Without them a replica could not tell a re-learned confirmation from one the user
        // already cleared, and could not tell a cleared base from one it should restore.
        for id in &cleared {
            let kept: BTreeMap<DeviceId, u32> = self
                .covered
                .get(*id)
                .map(|devices| {
                    devices
                        .iter()
                        .filter(|(_, amount)| **amount > 0)
                        .map(|(d, n)| (*d, *n))
                        .collect()
                })
                .unwrap_or_default();
            out.extend_from_slice(&(id.0.len() as u16).to_le_bytes());
            out.extend_from_slice(&(id.1.len() as u16).to_le_bytes());
            out.extend_from_slice(&(kept.len() as u16).to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(id.0.as_bytes());
            out.extend_from_slice(id.1.as_bytes());
            for (device, amount) in &kept {
                out.extend_from_slice(&device.0);
                out.extend_from_slice(&amount.to_le_bytes());
            }
        }
        // The checksum covers everything after the header, which is where the row records
        // are; the small fixed fields inside the header are validated by the decoder's own
        // range checks instead.
        let checksum = crate::dictionary::crc32(&out[STATE_HEADER..]);
        out[12..16].copy_from_slice(&checksum.to_le_bytes());
        out
    }

    /// Parse metadata written by [`SyncState::encode`]. `None` for anything this build cannot
    /// prove it understands, so a caller keeps the metadata it already had and simply loses
    /// the deduplication of the next merge — the profile itself is never at risk.
    pub fn decode(bytes: &[u8]) -> Option<Self> {
        if bytes.len() < STATE_HEADER || bytes.len() > MAX_SYNC_BYTES || &bytes[..8] != STATE_MAGIC
        {
            return None;
        }
        if u16::from_le_bytes(bytes[8..10].try_into().ok()?) != SYNC_VERSION
            || word(bytes, 12) != crate::dictionary::crc32(&bytes[STATE_HEADER..])
        {
            return None;
        }
        let device = read_device(bytes, 16);
        if !device.is_usable() {
            return None;
        }
        let mut state = Self::new(device);
        state.cleared_at = word(bytes, 32);
        // A peer *count*, walked as that many 16-byte identities below. The bound keeps one
        // damaged header from asking for an unbounded read; it is far above any real device set.
        let peers = word(bytes, 36) as usize;
        if peers > MAX_PEERS {
            return None;
        }
        state.generation = word(bytes, 40);
        let rows = word(bytes, 44) as usize;
        let coverage = word(bytes, 48) as usize;
        if rows > MAX_PROFILE_RECORDS || coverage > MAX_PROFILE_RECORDS {
            return None;
        }
        let mut at = STATE_HEADER;
        for _ in 0..peers {
            let peer = read_device(bytes.get(at..at + 16)?, 0);
            if !peer.is_usable() || peer == device || !state.peers.insert(peer) {
                return None;
            }
            at += 16;
        }
        for _ in 0..rows {
            let header = bytes.get(at..at + 12)?;
            let key_len = u16::from_le_bytes(header[0..2].try_into().ok()?) as usize;
            let text_len = u16::from_le_bytes(header[2..4].try_into().ok()?) as usize;
            let base = word(header, 4);
            let own = word(header, 8);
            at += 12;
            let counts = bytes.get(at..at + 4)?;
            let deltas = u16::from_le_bytes(counts[0..2].try_into().ok()?) as usize;
            at += 4;
            let key = std::str::from_utf8(bytes.get(at..at + key_len)?)
                .ok()?
                .to_owned();
            at += key_len;
            let text = std::str::from_utf8(bytes.get(at..at + text_len)?)
                .ok()?
                .to_owned();
            at += text_len;
            if !valid(&key, &text) || deltas > MAX_CONTRIBUTORS {
                return None;
            }
            let id = (key, text);
            let mut devices = BTreeMap::new();
            for _ in 0..deltas {
                let record = bytes.get(at..at + STATE_CONTRIBUTOR)?;
                at += STATE_CONTRIBUTOR;
                let device = read_device(record, 0);
                let delta = word(record, 16);
                if !device.is_usable() || delta == 0 {
                    return None;
                }
                devices.insert(device, delta);
            }
            if !devices.is_empty() {
                state.deltas.insert(id.clone(), devices);
            }
            if base != 0 {
                state.base.insert(id.clone(), base);
            }
            if own != 0 {
                state.own.insert(id, own);
            }
        }
        for _ in 0..coverage {
            let header = bytes.get(at..at + 8)?;
            let key_len = u16::from_le_bytes(header[0..2].try_into().ok()?) as usize;
            let text_len = u16::from_le_bytes(header[2..4].try_into().ok()?) as usize;
            let count = u16::from_le_bytes(header[4..6].try_into().ok()?) as usize;
            at += 8;
            let key = std::str::from_utf8(bytes.get(at..at + key_len)?)
                .ok()?
                .to_owned();
            at += key_len;
            let text = std::str::from_utf8(bytes.get(at..at + text_len)?)
                .ok()?
                .to_owned();
            at += text_len;
            if !valid(&key, &text) || count > MAX_CONTRIBUTORS {
                return None;
            }
            let mut devices = BTreeMap::new();
            for _ in 0..count {
                let record = bytes.get(at..at + STATE_CONTRIBUTOR)?;
                at += STATE_CONTRIBUTOR;
                let device = read_device(record, 0);
                let amount = word(record, 16);
                if !device.is_usable() || amount == 0 {
                    return None;
                }
                devices.insert(device, amount);
            }
            let id = (key, text);
            if !devices.is_empty() {
                state.covered.insert(id.clone(), devices);
            }
            // Naming the row is what retires its shared base, so it is recorded even when the
            // record carries no device amount at all.
            state.cleared_ids.insert(id);
        }
        (at == bytes.len()).then_some(state)
    }
}

impl Profile {
    /// Serialize this device's learned state, given the sync metadata that explains its
    /// counts.
    ///
    /// Each row reports the base once, then every peer's **lifetime** total alongside it and
    /// this device's own lifetime total, so a receiver can subtract its own clear boundary and
    /// re-derive the same decomposition exactly. Reporting the surviving figure instead would
    /// hide the confirmations a clear covered, and a replica could then no longer tell them from
    /// ones made after it.
    pub fn export_sync(&self, state: &SyncState) -> SyncExport {
        let rows = self
            .row_states()
            .map(|(key, text, row, _)| {
                let id = (key.to_owned(), text.to_owned());
                // The base this device actually holds. Reporting the whole count here would tell a
                // peer "all of this is history we already share", which is only true for the very
                // first contact — and claiming it on every export let a third device re-import the
                // same rows as a base and double them.
                let base = state.base_of(&id);
                let lifetime = state.lifetimes(self, &id);
                // Each device reports `base + its lifetime`. Reporting anything derived from the
                // local count instead would make this device publish figures for its peers, and
                // two devices would then disagree about the same row.
                let mut contributors: Vec<(DeviceId, u32, u32)> = lifetime
                    .iter()
                    .filter(|(device, _)| **device != state.device)
                    .map(|(device, total)| (*device, base, base.saturating_add(*total)))
                    .collect();
                let own = lifetime.get(&state.device).copied().unwrap_or(0);
                if own > 0 || contributors.is_empty() {
                    // Always report something: the decoder requires at least one entry, so a
                    // row whose own contribution is zero still needs its own figure when no peer
                    // has contributed. Otherwise the entry is omitted so that both sides
                    // export identical bytes after an exchange.
                    contributors.push((state.device, base, base.saturating_add(own)));
                }
                contributors.sort_unstable_by_key(|(id, _, _)| *id);
                SyncRow {
                    key: key.to_owned(),
                    text: text.to_owned(),
                    hits: row.hits,
                    trials: row.trials,
                    contributors,
                    generation: state.generation,
                }
            })
            .collect();
        SyncExport {
            device: state.device,
            clock: self.event_clock(),
            cleared_at: state.cleared_at,
            generation: state.generation,
            published: !state.peers.is_empty(),
            cleared: state
                .cleared_ids
                .iter()
                .chain(state.covered.keys())
                .collect::<BTreeSet<&RowId>>()
                .into_iter()
                .map(|(key, text)| ClearedRow {
                    key: key.clone(),
                    text: text.clone(),
                    covered: state
                        .covered
                        .get(&(key.clone(), text.clone()))
                        .map(|devices| {
                            devices
                                .iter()
                                .filter(|(_, amount)| **amount > 0)
                                .map(|(device, amount)| (*device, *amount))
                                .collect()
                        })
                        .unwrap_or_default(),
                })
                .collect(),
            rows,
        }
    }
}
