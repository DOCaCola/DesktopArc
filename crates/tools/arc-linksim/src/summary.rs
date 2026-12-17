// SPDX-License-Identifier: MPL-2.0

//! Means over the runs in result folders, printed as one markdown table with
//! a row per folder, profile, and scene. Folders of the same runs from
//! different builds come out next to each other for each profile.

use std::collections::BTreeMap;
use std::fs::File;
use std::io::{BufRead, BufReader};
use std::path::{Path, PathBuf};

use anyhow::Context;
use serde::Deserialize;

use crate::report::PhaseResult;
use crate::scene::Activity;

#[derive(clap::Args)]
pub struct Args {
    /// Folders with the reports and logs of runs.
    #[arg(required = true)]
    folders: Vec<PathBuf>,
}

/// The receiver's report as saved.
#[derive(Deserialize)]
struct SavedReport {
    profile: String,
    scene: String,
    phases: Vec<PhaseResult>,
}

const COLUMNS: [&str; 12] = [
    "scroll fps",
    "scroll age ms",
    "scroll age p95",
    "video fps",
    "video age ms",
    "video age p95",
    "video latency p50",
    "video Mbps",
    "frozen s",
    "link drops %",
    "loss cuts",
    "delay cuts",
];

pub fn run(args: Args) -> anyhow::Result<()> {
    let mut rows = Vec::new();
    for folder in &args.folders {
        let name =
            folder.file_name().map_or_else(|| folder.display().to_string(), |name| name.to_string_lossy().into());
        let mut runs: BTreeMap<(String, String), Vec<[Option<f64>; COLUMNS.len()]>> = BTreeMap::new();
        for entry in std::fs::read_dir(folder).with_context(|| format!("reading {}", folder.display()))? {
            let path = entry?.path();
            if path.extension().is_some_and(|extension| extension == "json") {
                let report: SavedReport = serde_json::from_slice(&std::fs::read(&path)?)
                    .with_context(|| format!("reading {}", path.display()))?;
                let values = run_values(&report, &path.with_extension(""))?;
                runs.entry((report.profile, report.scene)).or_default().push(values);
            }
        }
        rows.extend(runs.into_iter().map(|((profile, scene), runs)| (profile, scene, name.clone(), runs)));
    }
    // A stable sort keeps the folders in the order given.
    rows.sort_by(|a, b| (&a.0, &a.1).cmp(&(&b.0, &b.1)));

    println!("| profile | scene | folder | runs | {} |", COLUMNS.join(" | "));
    println!("|{}", "---|".repeat(COLUMNS.len() + 4));
    for (profile, scene, folder, runs) in rows {
        let cells: Vec<String> = (0..COLUMNS.len())
            .map(|column| {
                let values: Vec<f64> = runs.iter().filter_map(|values| values[column]).collect();
                if values.is_empty() {
                    "-".to_string()
                } else {
                    format!("{:.1}", values.iter().sum::<f64>() / values.len() as f64)
                }
            })
            .collect();
        println!("| {profile} | {scene} | {folder} | {} | {} |", runs.len(), cells.join(" | "));
    }
    Ok(())
}

/// The values of one run in the order of `COLUMNS`. A value is missing when
/// the scene has no phase of its kind. `run` is the report's path without
/// its extension, which the run's logs share.
fn run_values(report: &SavedReport, run: &Path) -> anyhow::Result<[Option<f64>; COLUMNS.len()]> {
    let mean = |activity: Activity, value: fn(&PhaseResult) -> f64| {
        let phases: Vec<&PhaseResult> = report.phases.iter().filter(|phase| phase.activity == Some(activity)).collect();
        (!phases.is_empty()).then(|| phases.iter().map(|phase| value(phase)).sum::<f64>() / phases.len() as f64)
    };
    let age_mean = |phase: &PhaseResult| phase.screen_age_ms.as_ref().map_or(0.0, |age| age.mean);
    let age_p95 = |phase: &PhaseResult| phase.screen_age_ms.as_ref().map_or(0.0, |age| age.p95);
    let frozen_s = report.phases.iter().map(|phase| phase.frozen_ms / 1000.0).sum();
    let send_log = std::fs::read_to_string(run.with_extension("send.log"))
        .with_context(|| format!("reading the send log of {}", run.display()))?;
    let count = |needle: &str| send_log.lines().filter(|line| line.contains(needle)).count() as f64;
    Ok([
        mean(Activity::Scroll, |phase| phase.shown_fps),
        mean(Activity::Scroll, age_mean),
        mean(Activity::Scroll, age_p95),
        mean(Activity::Video, |phase| phase.shown_fps),
        mean(Activity::Video, age_mean),
        mean(Activity::Video, age_p95),
        mean(Activity::Video, |phase| phase.latency_ms.p50),
        mean(Activity::Video, |phase| phase.sent_mbps),
        Some(frozen_s),
        Some(link_drop_percent(&run.with_extension("downlink.log"))?),
        Some(count("cut for loss")),
        Some(count("cut for delay")),
    ])
}

/// Share of the packets that entered the emulated downlink and never left
/// it, from Mahimahi's log, which marks arrivals with + and departures with -.
/// Cross traffic on the link counts as well.
fn link_drop_percent(log: &Path) -> anyhow::Result<f64> {
    let file = File::open(log).with_context(|| format!("reading {}", log.display()))?;
    let (mut arrivals, mut departures) = (0u64, 0u64);
    for line in BufReader::new(file).lines() {
        match line?.split_whitespace().nth(1) {
            Some("+") => arrivals += 1,
            Some("-") => departures += 1,
            _ => {}
        }
    }
    Ok(arrivals.saturating_sub(departures) as f64 * 100.0 / arrivals.max(1) as f64)
}
