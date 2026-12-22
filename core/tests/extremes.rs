//! The engine at the edges of its input: times near `u32::MAX`, gaps of weeks
//! between notes and every setting at its limits. `cargo test` builds with
//! overflow checks on, so any arithmetic that leaves its range panics here.

// test data is small, so the numeric casts cannot lose anything
#![allow(clippy::cast_possible_truncation)]

use melophos_core::{
    follow, follow_session, score, Event, FollowConfig, Follower, Note, ScoreConfig, Session,
};
use proptest::prelude::*;

/// Sorted times anywhere in the `u32` range, so neighbours may be a moment or weeks apart.
fn times(max: usize) -> impl Strategy<Value = Vec<u32>> {
    prop::collection::vec(any::<u32>(), 0..max).prop_map(|mut v| {
        v.sort_unstable();
        v
    })
}

/// Times that start late in the range and step by large gaps.
fn late_and_wide(max: usize) -> impl Strategy<Value = Vec<u32>> {
    (any::<u32>(), prop::collection::vec(0u32..1 << 30, 0..max)).prop_map(|(start, gaps)| {
        let mut t = start;
        gaps.iter()
            .map(|&g| {
                t = t.saturating_add(g);
                t
            })
            .collect()
    })
}

fn notes(times: &[u32], keys: &[u8]) -> Vec<Note> {
    times
        .iter()
        .zip(keys.iter().cycle())
        .map(|(&t_ms, &note)| Note { t_ms, note })
        .collect()
}

/// Each setting at its lower or upper limit, chosen by the bits of `pick`.
fn config_at_limits(pick: u8) -> FollowConfig {
    let bit = |n: u8| pick & (1 << n) != 0;
    FollowConfig {
        window_ms: if bit(0) { 10_000 } else { 1 },
        band: if bit(1) { 256 } else { 4 },
        pause_ms: if bit(2) { 60_000 } else { 500 },
        chord_ms: if bit(3) { 1_000 } else { 0 },
        relocate_after: if bit(4) { 8 } else { 2 },
    }
}

/// The live session with every revision applied, which a batch call must equal.
fn live(expected: &[Note], played: &[Note], config: FollowConfig) -> (Vec<Event>, Follower) {
    let mut follower = Follower::new(expected, config).unwrap();
    let mut view: Vec<Event> = Vec::new();
    for &note in played {
        let update = follower.push(note).unwrap();
        for r in update.revised {
            view[r.played_index as usize] = r;
        }
        view.push(update.event);
    }
    (view, follower)
}

const KEYS: [u8; 7] = [60, 62, 64, 65, 67, 69, 71];

proptest! {
    #![proptest_config(ProptestConfig::with_cases(256))]

    #[test]
    fn any_times_at_any_limits_are_followed_without_overflow(
        e in times(40), p in times(60), pick in 0u8..32, keys in prop::collection::vec(40u8..90, 1..8)
    ) {
        let expected = notes(&e, &keys);
        let played = notes(&p, &keys);
        let config = config_at_limits(pick);
        let (events, summary) = follow(&expected, &played, config).unwrap();
        prop_assert_eq!(events.len(), played.len());
        prop_assert!((0.0..=1.0).contains(&summary.accuracy));
        let (view, follower) = live(&expected, &played, config);
        prop_assert_eq!(view, events);
        prop_assert_eq!(follower.finish(), summary);
    }

    #[test]
    fn a_piece_played_late_in_the_range_with_wide_gaps_is_followed(
        e in late_and_wide(40), stretch in 1u32..4, pick in 0u8..32
    ) {
        // the same tune played at its own times or slower, so the clock measures
        // intervals of up to weeks and compares products of them
        let expected = notes(&e, &KEYS);
        let first = e.first().copied().unwrap_or(0);
        let played: Vec<Note> = expected
            .iter()
            .map(|n| Note {
                t_ms: first.saturating_add((n.t_ms - first).saturating_mul(stretch)),
                note: n.note,
            })
            .collect();
        let config = config_at_limits(pick);
        let (events, summary) = follow(&expected, &played, config).unwrap();
        prop_assert_eq!(events.len(), played.len());
        let (view, _) = live(&expected, &played, config);
        prop_assert_eq!(view, events);
        prop_assert!(summary.final_speed_ppm > 0);
    }

    #[test]
    fn a_tune_with_gaps_of_weeks_played_with_other_gaps_of_weeks_is_followed(
        written in prop::collection::vec(prop_oneof![1u32..2_000, 1_000_000_000u32..1_400_000_000], 1..4),
        played in prop::collection::vec(prop_oneof![1u32..2_000, 1_000_000_000u32..1_400_000_000], 1..4),
        pick in 0u8..32,
    ) {
        // the written and the played gaps are chosen apart, so an interval of weeks
        // in one is compared with an interval of weeks in the other
        let at = |gaps: &[u32]| -> Vec<Note> {
            let mut t = 0u32;
            std::iter::once(0)
                .chain(gaps.iter().copied())
                .enumerate()
                .map(|(i, g)| {
                    t = t.saturating_add(g);
                    Note { t_ms: t, note: KEYS[i % KEYS.len()] }
                })
                .collect()
        };
        let expected = at(&written);
        let played = at(&played);
        let config = config_at_limits(pick);
        let (events, _) = follow(&expected, &played, config).unwrap();
        prop_assert_eq!(events.len(), played.len());
        let (view, _) = live(&expected, &played, config);
        prop_assert_eq!(view, events);
    }

    #[test]
    fn a_long_hold_on_a_short_step_before_a_long_step_is_followed(
        short in 1u32..300, hold in 100_000_000u32..2_000_000_000, long in 100_000_000u32..2_000_000_000,
        late in 0u32..1_000, pick in 0u8..32,
    ) {
        // the clock compares the held interval with the long one that follows it:
        // the product of the two passes 2^63 when both are about a billion
        let expected = [
            Note { t_ms: 0, note: 60 },
            Note { t_ms: short, note: 62 },
            Note { t_ms: short + long, note: 64 },
        ];
        let played = [
            Note { t_ms: 0, note: 60 },
            Note { t_ms: hold, note: 62 },
            Note { t_ms: hold + long + late, note: 64 },
        ];
        let config = config_at_limits(pick);
        let (events, _) = follow(&expected, &played, config).unwrap();
        let (view, _) = live(&expected, &played, config);
        prop_assert_eq!(view, events);
    }

    #[test]
    fn a_jump_to_any_time_including_past_the_end_is_safe(
        e in times(30), p in times(40), to in any::<u32>(), at in 0usize..40
    ) {
        let expected = notes(&e, &KEYS);
        let played = notes(&p, &KEYS);
        prop_assume!(!played.is_empty());
        let at = at.min(played.len() - 1);
        let (events, _) = follow_session(
            &expected, &[], &played, Session::default(), &[(at as u32, to)], FollowConfig::default(),
        ).unwrap();
        prop_assert_eq!(events.len(), played.len());
        for ev in &events {
            prop_assert!(ev.position as usize <= expected.len());
        }
    }

    #[test]
    fn score_keeps_its_promises_for_any_input(
        e in times(60), p in times(80), keys in prop::collection::vec(40u8..90, 1..8), window in 0u32..20_000
    ) {
        let expected = notes(&e, &keys);
        let played = notes(&p, &keys);
        let s = score(&expected, &played, ScoreConfig { window_ms: window }).unwrap();
        prop_assert_eq!(s.expected, expected.len());
        prop_assert_eq!(s.hits + s.misses, s.expected);
        prop_assert_eq!(s.hits + s.wrong, played.len());
        prop_assert!((0.0..=1.0).contains(&s.accuracy));
        prop_assert_eq!(s.mean_timing_error_ms.is_some(), s.hits > 0);
        if let Some(m) = s.mean_timing_error_ms {
            // the sum is rounded once to f32, so the mean may sit a rounding step above the window
            prop_assert!(m >= 0.0 && f64::from(m) <= f64::from(window) * (1.0 + 1e-6));
        }
        prop_assert_eq!(score(&expected, &played, ScoreConfig { window_ms: window }).unwrap(), s);
    }
}

#[test]
fn a_held_note_of_eleven_days_before_a_written_gap_of_eleven_days_does_not_overflow() {
    let expected = [
        Note { t_ms: 0, note: 60 },
        Note {
            t_ms: 100,
            note: 62,
        },
        Note {
            t_ms: 1_000_000_100,
            note: 64,
        },
    ];
    let played = [
        Note { t_ms: 0, note: 60 },
        Note {
            t_ms: 1_000_000_000,
            note: 62,
        },
        Note {
            t_ms: 2_000_000_100,
            note: 64,
        },
    ];
    let (events, summary) = follow(&expected, &played, FollowConfig::default()).unwrap();
    assert_eq!(events.len(), 3);
    assert_eq!(summary.expected, 3);
}

#[test]
fn a_jump_past_the_last_note_leaves_every_later_press_unplaced_but_counted() {
    let expected: Vec<Note> = (0..8)
        .map(|i| Note {
            t_ms: i * 500,
            note: KEYS[i as usize % KEYS.len()],
        })
        .collect();
    let mut follower = Follower::new(&expected, FollowConfig::default()).unwrap();
    follower.jump_to(u32::MAX);
    for k in 0..4u32 {
        let update = follower.push(Note {
            t_ms: k * 500,
            note: 60,
        });
        assert!(update.is_ok());
    }
    assert!(follower.position() <= expected.len());
    let summary = follower.finish();
    assert_eq!(summary.expected, expected.len());
}

#[test]
fn with_no_note_in_play_every_press_is_wrong_and_the_place_and_tempo_hold() {
    use melophos_core::{Hand, Practise};
    let expected = [
        Note { t_ms: 0, note: 60 },
        Note {
            t_ms: 500,
            note: 62,
        },
    ];
    let hands = [Hand::Right, Hand::Right];
    let session = Session {
        start_ms: None,
        practise: Practise::Left,
    };
    let mut follower =
        Follower::with_session(&expected, &hands, session, FollowConfig::default()).unwrap();
    let speed = follower.speed_ppm();
    for k in 0..5u32 {
        let update = follower
            .push(Note {
                t_ms: k * 400,
                note: 60,
            })
            .unwrap();
        assert_eq!(update.event.position, 0);
        assert_eq!(update.event.speed_ppm, speed);
        assert_eq!(update.settled, k + 1);
    }
    assert_eq!(follower.position(), 0);
    assert_eq!(follower.speed_ppm(), speed);
    let summary = follower.finish();
    assert_eq!(summary.wrong, 5);
    assert_eq!(summary.played_expected, 0);
}

#[test]
fn a_batch_jump_that_names_no_press_is_refused() {
    let expected = [Note { t_ms: 0, note: 60 }];
    let played = [Note { t_ms: 0, note: 60 }];
    let at_end = follow_session(
        &expected,
        &[],
        &played,
        Session::default(),
        &[(1, 0)],
        FollowConfig::default(),
    );
    assert!(at_end.is_err());
    let none_played = follow_session(
        &expected,
        &[],
        &[],
        Session::default(),
        &[(0, 0)],
        FollowConfig::default(),
    );
    assert!(none_played.is_err());
}

#[test]
fn more_jumps_than_a_session_can_hold_are_refused() {
    use melophos_core::{FollowError, MAX_PLAYED};
    let expected = [Note { t_ms: 0, note: 60 }];
    let played = [Note { t_ms: 0, note: 60 }];
    let jumps = vec![(0u32, 0u32); MAX_PLAYED + 1];
    assert_eq!(
        follow_session(
            &expected,
            &[],
            &played,
            Session::default(),
            &jumps,
            FollowConfig::default()
        )
        .unwrap_err(),
        FollowError::BadJump {
            index: MAX_PLAYED as u32
        }
    );
}

#[test]
fn pause_ms_has_an_upper_limit() {
    let expected = [Note { t_ms: 0, note: 60 }];
    let ok = FollowConfig {
        pause_ms: 60_000,
        ..FollowConfig::default()
    };
    assert!(Follower::new(&expected, ok).is_ok());
    let over = FollowConfig {
        pause_ms: 60_001,
        ..FollowConfig::default()
    };
    assert!(Follower::new(&expected, over).is_err());
    let max = FollowConfig {
        pause_ms: u32::MAX,
        ..FollowConfig::default()
    };
    assert!(Follower::new(&expected, max).is_err());
}
