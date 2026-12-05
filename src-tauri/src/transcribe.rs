//! A recording's samples to timed segments: pktito's transcription of a
//! whole recording (pk_asr_transcribe: chunks of at most 30 s cut at the
//! silences, the silence left out, and speech the model wrote no word for
//! heard again), split into sentences timed by pktito's word timestamps,
//! which each segment keeps, word by word, for the window to follow
//! playback with. The retry was measured here first (2026-10-26) and went
//! into pktito with its numbers (its core/transcribe.c and README,
//! "Transcribing a recording"); on AliceBench both models' tokens came out
//! of pktito's the same as of this file's own, every one (2026-10-29).

use crate::pktito::{self, Asr, Diar, Done, Model, Span, Tok};
use serde::{Deserialize, Serialize};
use std::path::Path;

// A line is a sentence (pk_sentences, core/sentences.c; libpktito's
// README, "Sentences", has its ends measured): at . ? ! or an ellipsis, not
// before a small letter or after an abbreviation the times say ends
// nothing; and one past 30 s is broken into parts of 10 to 20 s, after the
// last , ; : or dash there, else at the longest pause. That break was this
// file's before the library took it. Cutting at whichever word crossed
// 20 s, as before it, left 16 tails under 5 s on AliceBench's whole book
// with v2 ("of the mock turtle's heavy sobs."). Over 343 h of other English
// (lectures, two parliaments, meetings, doctor visits, courts, NASA; v2,
// simulated on pktito-c's words, 2026-11-04) the break came 2.8 times an
// hour, every one at a , ; : or dash (52%) or a pause of 0.3 s or more
// (47%), with 0.17 lines under 5 s beside a break an hour; the 20 s cut
// broke 11.4 an hour, 79% at neither. Cutting at 20 s / 6-14, at 40 s /
// 15-25, at 250 characters, at pauses alone, or into even parts each
// measured worse on one of those or on line length. With v3 on 10.3 h of
// LibriVox in German, French, Italian, Dutch, Polish, Portuguese and
// Spanish (2026-11-04): 16.4 breaks an hour, most in Cervantes's Spanish
// and in Dutch, where 13% and 9% of sentences run past 30 s; 1% at neither
// mark nor pause, against the 20 s cut's 78% (33.1 an hour).

/// PKTITO_THREADS, for finding out what a machine does on fewer threads (the
/// engine CLI's -t); unset, 0: one a core, and pktito's choice among them.
pub fn threads_wanted() -> i32 {
    std::env::var("PKTITO_THREADS")
        .ok()
        .and_then(|t| t.trim().parse().ok())
        .unwrap_or(0)
}

/// The threads a phone's diarizer is made on, from what its races kept
/// before (diar-threads.json in dir, the models folder): the count two races
/// in a row kept on this system and app build (here, Device::here), else 0,
/// one a core and the race again. A phone makes a diarizer for each
/// recording, and a diarizer given 0 on a chip of more kinds of core than
/// one races every core against all but the slowest kind on its first
/// chunks; on a Galaxy S24 the race kept 6 of 8 and cost about 0.3 s a
/// recording over 6 given (pktito's backend/neon-dp/CLIMB.md, 2026-11-24).
/// Two that agree, since a race another app's load turned may keep the
/// wrong count; a new system or build races again. PKTITO_THREADS first.
pub fn diar_threads(dir: &Path, here: &str) -> i32 {
    let wanted = threads_wanted();
    if wanted != 0 {
        return wanted;
    }
    let k = Raced::read(dir);
    match k.races.as_slice() {
        [.., a, b] if k.here == here && a == b && *b > 0 => *b,
        _ => 0,
    }
}

/// A phone's diarizer let go: where it was made with 0 (diar_threads) and
/// its race was run, the count it kept is remembered for the next.
pub fn diar_ran(dir: &Path, here: &str, given: i32, diar: &Diar) {
    if given != 0 || !diar.settled() {
        return;
    }
    let mut k = Raced::read(dir);
    if k.here != here {
        k = Raced {
            here: here.to_string(),
            races: vec![],
        };
    }
    k.races.push(diar.threads());
    let n = k.races.len();
    k.races.drain(..n.saturating_sub(2));
    if let Ok(text) = serde_json::to_string(&k) {
        let _ = std::fs::write(dir.join("diar-threads.json"), text);
    }
}

/// What diar-threads.json keeps: the system and app build its races ran
/// on, and the last two counts they kept.
#[derive(Default, Serialize, Deserialize)]
struct Raced {
    here: String,
    races: Vec<i32>,
}

impl Raced {
    fn read(dir: &Path) -> Raced {
        std::fs::read_to_string(dir.join("diar-threads.json"))
            .ok()
            .and_then(|t| serde_json::from_str(&t).ok())
            .unwrap_or_default()
    }
}

#[derive(Clone, PartialEq, Serialize, Deserialize)]
pub struct Word {
    pub start: f64,
    pub end: f64,
    pub text: String,
}

#[derive(Clone, Serialize, Deserialize)]
pub struct Segment {
    pub start: f64,
    pub end: f64,
    pub text: String,
    pub words: Vec<Word>,
    /// Who said it, numbered from 1 in the order the speakers' first words
    /// come, where the transcript has speakers; a change of speaker ends a
    /// sentence, so a segment is one speaker's. Left out of the JSON without
    /// them, so that a transcript without speakers is the bytes it was.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub speaker: Option<u32>,
}

/// A stretch of one speaker's speech, in seconds, its speaker numbered as
/// the segments are: the window's speaker bar. Stretches overlap where two
/// speak at once.
#[derive(Clone, Serialize, Deserialize)]
pub struct Stretch {
    pub start: f64,
    pub end: f64,
    pub speaker: u32,
}

/// Who said what, for a transcription with speakers: the diarizer's model
/// and a diarizer for it, fed the recording ahead of the transcription in the
/// same pass (Heard), and, once a run has heard the whole recording, each
/// speaker's stretches of speech.
pub struct Speakers<'a> {
    pub model: &'a Model,
    pub diar: &'a mut Diar,
    pub stretches: Vec<Stretch>,
    /// Whether a run heard the whole recording: not one stopped, nor one
    /// whose speakers were turned off partway. The transcript names its
    /// diarizer where it did, though no one spoke in it (the JSON's
    /// "speakers": [], as pktito-c's)
    pub heard: bool,
    /// Whether the window's switch has turned speakers off partway (off_when)
    off: Option<Box<dyn Fn() -> bool + 'a>>,
    /// What to say as a voice is held and the speakers are heard again
    /// (on_recheck)
    recheck: Option<Box<dyn Fn(f64, f64) + 'a>>,
}

impl<'a> Speakers<'a> {
    pub fn new(model: &'a Model, diar: &'a mut Diar) -> Speakers<'a> {
        Speakers {
            model,
            diar,
            stretches: Vec::new(),
            heard: false,
            off: None,
            recheck: None,
        }
    }

    /// Told (from, to), in seconds, as a voice is held and the diarizer hears
    /// the recording again from `from` to where it had got, the
    /// transcription waiting meanwhile (pktito::Hold::notify): for the
    /// screen to say so ("Rechecking speakers").
    pub fn on_recheck(mut self, f: impl Fn(f64, f64) + 'a) -> Speakers<'a> {
        self.recheck = Some(Box::new(f));
        self
    }

    /// Speakers the window's switch can turn off while the run goes on
    /// (main.rs, quiet): from the next chunk the diarizer is fed no more,
    /// and the transcript has no speakers, as one transcribed without them.
    pub fn off_when(mut self, off: impl Fn() -> bool + 'a) -> Speakers<'a> {
        self.off = Some(Box::new(off));
        self
    }
}

/// Parakeet's encoder frame, 80 ms at 16 kHz, in samples: the words' times
/// are whole frames (pk_speakers' frame).
const FRAME: u32 = 1280;

/// The speaker bar while find goes (its progress): the stretches of speech
/// in the diarizer's rows so far, each numbered as find numbers its speaker,
/// by first word, and only once that speaker has said a word whose rows are
/// all in, so that no stretch changes colour when the find ends. closed
/// holds those that have ended, in the order they could be numbered; open
/// those going where the rows stop, cut there. The stretches are
/// pk_speaker_segments' runs over one half, found as the rows come
/// (find_as_it_goes_is_found checks them against the end's). drawn counts
/// the times the bar started over: a voice held late takes rows already
/// given (find_in), every stretch is found again, and closed may then be
/// shorter than it was.
#[derive(Default)]
pub struct SoFar {
    pub closed: Vec<Stretch>,
    pub open: Vec<Stretch>,
    pub drawn: u32,
}

/// What of a find's bar its caller has passed on to the screen, which
/// keeps the stretches ended and is sent only the new ones (main.rs,
/// Finding; ios.rs and android.rs, the bar's JSON).
#[derive(Default)]
pub struct Sent {
    closed: usize,
    drawn: u32,
}

impl Sent {
    /// bar's stretches ended since the last call; and true where the bar
    /// started over since then: all of them then, in place of what the
    /// screen has. Taken as closed[sent..] alone, a 65-minute recording
    /// whose bar started over with 325 stretches after 341 were sent
    /// stopped the find (an iPhone 16e and the Simulator, 2026-12-05).
    pub fn more<'a>(&mut self, bar: &'a SoFar) -> (bool, &'a [Stretch]) {
        let again = bar.drawn != self.drawn;
        if again {
            self.drawn = bar.drawn;
            self.closed = 0;
        }
        let from = self.closed.min(bar.closed.len());
        self.closed = bar.closed.len();
        (again, &bar.closed[from..])
    }
}

/// find's bar as the diarizer's rows come (SoFar)
struct Growing {
    width: usize,
    /// samples a row: 160, 10 ms (pk_model_frame_seconds)
    row: i64,
    /// rows looked through for stretches
    scanned: usize,
    /// each column's stretch going where the rows stop: its first row
    going: Vec<Option<usize>>,
    /// stretches ended of columns not numbered yet: the column, its rows
    waiting: Vec<(usize, usize, usize)>,
    /// words given their speakers
    said: usize,
    number: Vec<u32>,
    count: u32,
    so_far: SoFar,
}

impl Growing {
    fn new(model: &Model) -> Growing {
        let width = model.speakers();
        Growing {
            width,
            row: (model.frame_seconds() * model.rate() as f64).round() as i64,
            scanned: 0,
            going: vec![None; width],
            waiting: Vec::new(),
            said: 0,
            number: vec![0; width],
            count: 0,
            so_far: SoFar::default(),
        }
    }

    /// The bar again for rows, all the diarizer has handed over, of the
    /// recording whose words are words.
    fn grow(&mut self, model: &Model, rows: &[f32], words: &[Span]) {
        let n = rows.len() / self.width.max(1);
        // the words whose rows are all in, numbered as find numbers them:
        // pk_speakers takes a word's frames and the one before, and frame
        // j's rows are those that start in it
        let (f, have) = (FRAME as i64, n as i64 * self.row);
        let heard = words[self.said..]
            .iter()
            .take_while(|w| {
                let f0 = w.start / f;
                ((w.end + f - 1) / f).max(f0 + 1) * f <= have
            })
            .count();
        let k = self.said + heard;
        if k > self.said {
            for c in pktito::speakers(model, rows, FRAME, &words[self.said..k]) {
                let m = &mut self.number[c as usize];
                if *m == 0 {
                    self.count += 1;
                    *m = self.count;
                }
            }
            self.said = k;
        }
        for r in self.scanned..n {
            for (s, going) in self.going.iter_mut().enumerate() {
                match (*going, rows[r * self.width + s] > 0.5) {
                    (None, true) => *going = Some(r),
                    (Some(a), false) => {
                        self.waiting.push((s, a, r));
                        *going = None;
                    }
                    _ => {}
                }
            }
        }
        self.scanned = n;
        let (rate, row, number) = (model.rate() as f64, self.row, &self.number);
        let stretch = |s: usize, a: usize, b: usize| Stretch {
            start: (a as i64 * row) as f64 / rate,
            end: (b as i64 * row) as f64 / rate,
            speaker: number[s],
        };
        let closed = &mut self.so_far.closed;
        self.waiting.retain(|&(s, a, b)| {
            if number[s] == 0 {
                return true;
            }
            closed.push(stretch(s, a, b));
            false
        });
        self.so_far.open = self
            .going
            .iter()
            .enumerate()
            .filter_map(|(s, g)| g.filter(|_| number[s] > 0).map(|a| stretch(s, a, n)))
            .collect();
    }
}

/// Who said what in a finished transcript, from its recording x, without
/// transcribing it again: the diarizer (model and diar) over the whole of
/// x, each word given its speaker by NeMo's rule (pk_speakers), numbered
/// from 1 by first word as a transcription with speakers numbers them, and
/// a segment that two speakers share cut where the speaker changes, as
/// pk_sentences cuts one, each part's text its words' with a space between.
/// The segments, and each speaker's stretches for the bar. The window,
/// Android and iOS all find them here.
///
/// progress(fraction of x heard, the bar so far) comes after each hundredth
/// of it, for a meter and for the bar to fill in as the speakers are heard
/// (SoFar): x goes to the diarizer in pieces, whose sizes change none of its
/// rows (pk_diar_feed; find_in_pieces_is_whole checks it).
pub fn find(
    model: &Model,
    diar: &mut Diar,
    x: &[f32],
    segments: Vec<Segment>,
    progress: impl FnMut(f64, &SoFar),
) -> Result<(Vec<Segment>, Vec<Stretch>), String> {
    find_in(model, diar, &x, segments, progress)
}

/// The same of a recording still being read (LIB-8's Growing): the
/// diarizer hears each piece as the decoder gets to it, so that finding the
/// speakers of a transcript whose recording is not in the cache takes about
/// as long as the decoder or the diarizer alone, not the two one after the
/// other. Its rows are those of find on the decoded array: the pieces' sizes
/// change none of them (pk_diar_feed), and the samples are the same bits
/// (decode_fd_into). The progress is over the container's length until the
/// decoder ends. A recording that fails or is cancelled fails the call.
pub fn find_growing(
    model: &Model,
    diar: &mut Diar,
    x: &pktito::Growing,
    segments: Vec<Segment>,
    progress: impl FnMut(f64, &SoFar),
) -> Result<(Vec<Segment>, Vec<Stretch>), String> {
    find_in(model, diar, &x, segments, progress)
}

fn find_in(
    model: &Model,
    diar: &mut Diar,
    x: &impl Recording,
    segments: Vec<Segment>,
    mut progress: impl FnMut(f64, &SoFar),
) -> Result<(Vec<Segment>, Vec<Stretch>), String> {
    let rate = model.rate() as f64;
    let at = |s: f64| (s * rate).round() as i64;
    let spans: Vec<Span> = segments
        .iter()
        .flat_map(|s| s.words.iter())
        .map(|w| Span {
            start: at(w.start),
            end: at(w.end),
        })
        .collect();
    // the held run (libpktito docs/SHORT_SPEAKERS.md), asked for its rows a
    // hundredth of the recording at a time, a second at least, for the bar;
    // a voice held later takes rows given back, and the bar is drawn again
    let mut hold = pktito::Hold::new(diar, model, x.source())?;
    let width = model.speakers();
    let row = (model.frame_seconds() * model.rate() as f64)
        .round()
        .max(1.0) as usize;
    let mut bar = Growing::new(model);
    let mut given = 0;
    let mut drawn = 0;
    loop {
        let piece = (x.length().max(given * row) / 100).max(model.rate()) / row;
        let (rows, from) = hold.to(given + piece.max(1))?;
        let n = rows.len() / width;
        if from < given {
            drawn += 1;
            bar = Growing::new(model);
            bar.so_far.drawn = drawn;
        }
        bar.grow(model, rows, &spans);
        progress(
            (n * row) as f64 / x.length().max(n * row).max(1) as f64,
            &bar.so_far,
        );
        if n < given + piece.max(1) {
            break;
        }
        given = n;
    }
    let held = hold.end()?;
    // all of it heard, the bar's last before the end's (a held run's rows
    // stop short of the samples' end by a part of a row)
    progress(1.0, &bar.so_far);
    let rows = held.rows.clone();
    let mut column = pktito::speakers(model, &rows, FRAME, &spans);
    held.others(&spans, &mut column);
    let mut number = vec![0u32; model.speakers()];
    let mut count = 0;
    let mut said = column.iter().map(|&c| {
        // "other": a held voice that took no number
        if c < 0 {
            return 0;
        }
        let n = &mut number[c as usize];
        if *n == 0 {
            count += 1;
            *n = count;
        }
        *n
    });
    let mut out = Vec::new();
    for s in segments {
        let who: Vec<u32> = s.words.iter().map(|_| said.next().unwrap_or(1)).collect();
        if who.windows(2).all(|p| p[0] == p[1]) {
            let speaker = who.first().copied().unwrap_or(1);
            out.push(Segment {
                speaker: Some(speaker),
                ..s
            });
            continue;
        }
        // a run of one speaker's words, a segment of its own
        let mut k = 0;
        while k < s.words.len() {
            let mut e = k + 1;
            while e < s.words.len() && who[e] == who[k] {
                e += 1;
            }
            let words = s.words[k..e].to_vec();
            out.push(Segment {
                start: words[0].start,
                end: words[words.len() - 1].end,
                text: words
                    .iter()
                    .map(|w| w.text.as_str())
                    .collect::<Vec<_>>()
                    .join(" "),
                words,
                speaker: Some(who[k]),
            });
            k = e;
        }
    }
    let stretches = pktito::speaker_segments(model, &rows)
        .into_iter()
        .filter_map(|g| {
            let n = *number.get(g.speaker as usize)?;
            (n > 0).then(|| Stretch {
                start: g.start as f64 / rate,
                end: g.end as f64 / rate,
                speaker: n,
            })
        })
        .chain(others(&held, rate))
        .collect();
    Ok((out, stretches))
}

/// Transcribe x, calling progress(fraction of the audio done, the segments
/// just finished) after each chunk; stop(), before the first and after each
/// but the last, says whether to stop there. With speakers, each segment is
/// one speaker's and says whose. The segments, and whether they are all of
/// it.
///
/// A sentence a chunk ends in the middle of is carried into the next: a
/// chunk's last word ends a segment only where a sentence ends or the
/// recording does, as any other word does. pktito cuts its chunks at the
/// silences, of at most 30 s, so about half of them fall inside a sentence
/// (long40: 150 of 310 cuts with v2, 133 with v3, libpktito's count), and
/// each became a sentence's end on the screen; with the far side of a cut
/// heard as context (libpktito's stitch) the model rarely punctuates one
/// (the 26 English test clips: false sentence ends at the cuts, v2 37% to
/// 1%, v3 19% to 4%), so a chunk that ends with no . ? or ! is almost
/// always one still in mid-sentence.
pub fn run(
    model: &Model,
    asr: &mut Asr,
    x: &[f32],
    speakers: Option<&mut Speakers>,
    progress: impl FnMut(f64, &[Segment]),
    stop: impl Fn() -> bool,
) -> Result<(Vec<Segment>, bool), String> {
    run_windows(model, asr, x, speakers, progress, stop).map(|(segs, _, whole)| (segs, whole))
}

/// A chunk pktito transcribed, for measuring its cuts (pktito-cli's -f
/// json): the stretch of the recording whose words are its own (pk_chunk_out.at),
/// in seconds, how many of the transcript's words are its, in order, and
/// how many stretches of it were heard again (pk_asr_transcribe's retry).
#[derive(Clone, Copy)]
pub struct Window {
    pub start: f64,
    pub end: f64,
    pub words: usize,
    pub retried: i32,
}

/// run(), and each chunk's window.
pub fn run_windows(
    model: &Model,
    asr: &mut Asr,
    x: &[f32],
    speakers: Option<&mut Speakers>,
    progress: impl FnMut(f64, &[Segment]),
    stop: impl Fn() -> bool,
) -> Result<(Vec<Segment>, Vec<Window>, bool), String> {
    let call = |each: &mut dyn FnMut(&Done) -> bool| asr.transcribe(x, each);
    run_with(model, &x, call, speakers, progress, stop, || 0)
}

/// run() of a recording still being read (LIB-8): its sentences as the
/// chunks come, while the decoder fills x, the progress against the
/// container's length until the end. Where the run goes to the end, the
/// transcript is made again from every chunk's last coming, in order, as
/// run() makes it from the decoded array: the same sentences, words and
/// speakers, a provisional chunk's retried words in their places, which
/// the apps put in place of what they showed (the transcript at the end).
pub fn run_growing(
    model: &Model,
    asr: &mut Asr,
    x: &pktito::Growing,
    speakers: Option<&mut Speakers>,
    progress: impl FnMut(f64, &[Segment]),
    stop: impl Fn() -> bool,
) -> Result<(Vec<Segment>, bool), String> {
    let call = |each: &mut dyn FnMut(&Done) -> bool| asr.transcribe_growing(x, each);
    run_with(model, &x, call, speakers, progress, stop, || x.estimate())
        .map(|(segs, _, whole)| (segs, whole))
}

/// A chunk as it came last (Done's own copy), for the transcript made again
/// at a growing recording's end.
struct Kept {
    start: i64,
    end: i64,
    toks: Vec<Tok>,
    retried: i32,
    at_frame: i32,
}

/// The run of a recording, a decoded array's or a growing one's: call runs
/// the transcription with the chunk callback it is given; estimate, the
/// recording's samples while pk_chunk_out's total is 0.
fn run_with<X: Recording>(
    model: &Model,
    x: &X,
    call: impl FnOnce(&mut dyn FnMut(&Done) -> bool) -> Result<bool, String>,
    speakers: Option<&mut Speakers>,
    mut progress: impl FnMut(f64, &[Segment]),
    stop: impl Fn() -> bool,
    estimate: impl Fn() -> usize,
) -> Result<(Vec<Segment>, Vec<Window>, bool), String> {
    let rate = model.rate() as f64;
    let mut all = Vec::new();
    let mut windows = Vec::new();
    if stop() {
        return Ok((all, windows, false));
    }
    let mut heard = speakers.map(|s| Heard::new(s, x.source())).transpose()?;
    // speakers turned off partway (Speakers::off_when)
    let mut dropped = false;
    let mut open = Open::default();
    let mut done = 0.0;
    // the diarizer's trouble, which ends the run as the chunk callback can't
    let mut failed = None;
    // each chunk as it came last, by its place; whether any came twice
    let mut kept: Vec<Option<Kept>> = Vec::new();
    let mut again = false;
    let whole = call(&mut |c: &Done| {
        if kept.len() <= c.i {
            kept.resize_with(c.i + 1, || None);
        }
        let first = kept[c.i].is_none();
        kept[c.i] = Some(Kept {
            start: c.start,
            end: c.end,
            toks: c.toks.to_vec(),
            retried: c.retried,
            at_frame: c.at_frame,
        });
        // a provisional chunk's second coming: its words go into the
        // transcript made again at the end
        if !first {
            again = true;
            return !c.last && stop();
        }
        let stopping = !c.last && stop();
        let held = open.words(model);
        // the recording's end, or where it stops: the sentence still open ends
        let end = c.last || stopping;
        if heard.as_ref().is_some_and(|h| h.turned_off()) {
            heard = None;
            dropped = true;
        }
        let spk = match heard.as_mut().map(|h| h.tokens(model, c)).transpose() {
            Ok(s) => s,
            Err(why) => {
                failed = Some(why);
                return true;
            }
        };
        let segs = sentences(
            model,
            c.toks,
            spk.as_deref(),
            Place {
                offset: c.start as f64 / rate,
                base: c.at_frame,
                stop: c.end as f64 / rate,
                done: end,
            },
            &mut open,
        );
        // its words: those it ended in sentences and those it left open,
        // less the ones open from before it
        let words = (segs.iter().map(|s| s.words.len()).sum::<usize>() + open.words(model))
            .saturating_sub(held);
        windows.push(Window {
            start: c.start as f64 / rate,
            end: c.end as f64 / rate,
            words,
            retried: c.retried,
        });
        done = match c.total {
            0 => (c.end as f64 / estimate().max(1) as f64).min(0.99),
            total => c.done as f64 / total as f64,
        };
        progress(done, &segs);
        all.extend(segs);
        stopping
    })?;
    if let Some(why) = failed {
        return Err(why);
    }
    // a growing recording heard to its end, or one with speakers: the
    // transcript as the decoded array's run makes it, from each chunk's
    // last coming, and its speakers from the held run's rows as they ended
    if whole && (again || x.growing() || heard.is_some()) {
        if let Some(h) = heard.as_mut() {
            h.end()?;
            h.renumber();
        }
        let n = kept.len();
        let mut open = Open::default();
        let (mut segs, mut wins) = (Vec::new(), Vec::new());
        for (i, k) in kept.iter().enumerate() {
            let Some(k) = k else {
                return Err("a chunk did not come".into());
            };
            let c = Done {
                i,
                provisional: false,
                start: k.start,
                end: k.end,
                toks: &k.toks,
                retried: k.retried,
                last: i + 1 == n,
                done: 0,
                total: 0,
                at_frame: k.at_frame,
            };
            let held = open.words(model);
            let spk = heard.as_mut().map(|h| h.tokens(model, &c)).transpose()?;
            let s = sentences(
                model,
                c.toks,
                spk.as_deref(),
                Place {
                    offset: c.start as f64 / rate,
                    base: c.at_frame,
                    stop: c.end as f64 / rate,
                    done: c.last,
                },
                &mut open,
            );
            let words = (s.iter().map(|s| s.words.len()).sum::<usize>() + open.words(model))
                .saturating_sub(held);
            wins.push(Window {
                start: c.start as f64 / rate,
                end: c.end as f64 / rate,
                words,
                retried: c.retried,
            });
            segs.extend(s);
        }
        segs.extend(open.close(model));
        all = segs;
        windows = wins;
        if dropped {
            for s in all.iter_mut() {
                s.speaker = None;
            }
        }
        if let Some(h) = heard {
            h.stretches()?;
        }
        return Ok((all, windows, whole));
    }
    // a sentence still open where pktito ended with no last chunk to close it
    let mut rest: Vec<Segment> = open.close(model).into_iter().collect();
    // none of the speakers found before they were turned off: the
    // transcript is one without them, whose speakers the switch finds
    // again from the recording
    if dropped {
        for s in all.iter_mut().chain(rest.iter_mut()) {
            s.speaker = None;
        }
    }
    if !rest.is_empty() {
        progress(done, &rest);
        all.extend(rest);
    }
    if let (Some(h), true) = (heard, whole) {
        h.stretches()?;
    }
    Ok((all, windows, whole))
}

/// A recording as run_with and find read it beside the transcription, for
/// the held run, which reads it as the library does (pk_audio): a growing
/// one's samples once the decoder has them.
trait Recording {
    /// Whether it is still being read as it is transcribed.
    fn growing(&self) -> bool;
    /// Its length in samples: a growing one's the container's word for it
    /// until the decoder ends (Growing::estimate).
    fn length(&self) -> usize;
    /// As the library reads it, for the held run (pktito::Hold).
    fn source(&self) -> pktito::Source<'_>;
}

impl Recording for &[f32] {
    fn growing(&self) -> bool {
        false
    }
    fn length(&self) -> usize {
        self.len()
    }
    fn source(&self) -> pktito::Source<'_> {
        pktito::Source::Floats(self)
    }
}

impl Recording for &pktito::Growing {
    fn growing(&self) -> bool {
        true
    }
    fn length(&self) -> usize {
        self.estimate()
    }
    fn source(&self) -> pktito::Source<'_> {
        pktito::Source::Growing(self)
    }
}

/// What a run with speakers keeps (Speakers): the held run (pktito::Hold,
/// libpktito docs/SHORT_SPEAKERS.md), its rows so far, whether it has given
/// them all, and each diarizer column's speaker, numbered from 1 in the
/// order its first word comes (0 until it says one), as pktito-c numbers
/// them (cli.c's chunk_words); the library's columns are numbered by who
/// speaks first. A voice under a minute that has gone quiet is taken out of
/// the diarizer's numbers later in the run, and the rows from before its
/// first word are heard again: the speakers named while it goes are the
/// rows' as they stand, and the transcript is made again at the end from
/// the rows as they ended (run_with), a held voice that took no number
/// speaker 0, "other" (pk_held_others).
struct Heard<'h> {
    model: &'h Model,
    hold: Option<pktito::Hold<'h>>,
    held: Option<pktito::Held>,
    stretches: &'h mut Vec<Stretch>,
    heard: &'h mut bool,
    off: Option<&'h (dyn Fn() -> bool + 'h)>,
    rows: Vec<f32>,
    ended: bool,
    number: Vec<u32>,
    count: u32,
}

impl<'h> Heard<'h> {
    fn new<'a: 'h>(s: &'h mut Speakers<'a>, x: pktito::Source<'h>) -> Result<Heard<'h>, String> {
        let Speakers {
            model,
            diar,
            stretches,
            heard,
            off,
            recheck,
        } = s;
        let model: &'h Model = model;
        stretches.clear();
        let mut hold = pktito::Hold::new(diar, model, x)?;
        if let Some(f) = recheck.as_deref() {
            hold.notify(f);
        }
        Ok(Heard {
            model,
            hold: Some(hold),
            held: None,
            stretches,
            heard,
            off: off.as_deref(),
            rows: Vec::new(),
            ended: false,
            number: vec![0; model.speakers()],
            count: 0,
        })
    }

    fn turned_off(&self) -> bool {
        self.off.is_some_and(|off| off())
    }

    /// The speaker of each of a chunk's tokens, its word's: the held run's
    /// rows asked for until they cover the encoder frame the chunk's last
    /// word ends in, or are all there are (pk_hold_to), then each word's by
    /// NeMo's rule (pk_speakers), its samples those of its frames from the
    /// chunk's start, as pktito-c's are; once the run has ended, a held
    /// voice that took no number "other", 0.
    fn tokens(&mut self, model: &Model, c: &Done) -> Result<Vec<i32>, String> {
        let frame = (model.frame_seconds() * model.rate() as f64).round() as i64;
        let row = (self.model.frame_seconds() * self.model.rate() as f64).round() as i64;
        let width = self.model.speakers();
        let words = model.words(c.toks);
        let spans: Vec<Span> = words
            .iter()
            .map(|w| Span {
                start: c.start + w.start as i64 * frame,
                end: c.start + w.end as i64 * frame,
            })
            .collect();
        // through the end of the frame holding the last word's last sample
        let need = spans
            .last()
            .map_or(0, |w| ((w.end - 1).max(0) / frame + 1) * frame);
        let want = ((need + row - 1) / row).max(0) as usize;
        if !self.ended && self.rows.len() / width < want {
            if let Some(hold) = self.hold.as_mut() {
                let (rows, from) = hold.to(want)?;
                // the rows from `from` on as the run has them now: a voice
                // held took some back and they were heard again
                self.rows.truncate((from * width).min(self.rows.len()));
                self.rows.extend_from_slice(&rows[self.rows.len()..]);
                self.ended = rows.len() / width < want;
            }
        }
        let mut column = pktito::speakers(self.model, &self.rows, frame as u32, &spans);
        if let Some(held) = &self.held {
            held.others(&spans, &mut column);
        }
        let mut out = vec![-1i32; c.toks.len()];
        for (w, &col) in words.iter().zip(&column) {
            let who = match col {
                // "other": a held voice that took no number
                c if c < 0 => 0,
                c => {
                    let n = &mut self.number[c as usize];
                    if *n == 0 {
                        self.count += 1;
                        *n = self.count;
                    }
                    *n
                }
            };
            for k in w.tok..w.tok + w.ntok {
                out[k as usize] = who as i32;
            }
        }
        // every token is in a word (pk_words); one that were not would take
        // the speaker before it
        let mut last = out.iter().copied().find(|&s| s >= 0).unwrap_or(1);
        for s in out.iter_mut() {
            if *s < 0 {
                *s = last;
            }
            last = *s;
        }
        Ok(out)
    }

    /// The run heard to its end (pk_hold_end): the rows as they ended, the
    /// held voices placed and one voice's two numbers joined, for the
    /// transcript made again from them.
    fn end(&mut self) -> Result<(), String> {
        if let Some(hold) = self.hold.take() {
            let held = hold.end()?;
            self.rows = held.rows.clone();
            self.held = Some(held);
            self.ended = true;
        }
        Ok(())
    }

    /// Speakers numbered anew by their first words, for the transcript made
    /// again from the start (run_with): the rows stay, as the recording's.
    fn renumber(&mut self) {
        self.number.iter_mut().for_each(|n| *n = 0);
        self.count = 0;
    }

    /// The recording heard through: each speaker's stretches of speech, from
    /// every row, for those who said a word, numbered as their segments are,
    /// and a held voice's that took no number, "other", 0.
    fn stretches(mut self) -> Result<(), String> {
        self.end()?;
        let rate = self.model.rate() as f64;
        let mut out: Vec<Stretch> = pktito::speaker_segments(self.model, &self.rows)
            .into_iter()
            .filter_map(|g| {
                let n = *self.number.get(g.speaker as usize)?;
                (n > 0).then(|| Stretch {
                    start: g.start as f64 / rate,
                    end: g.end as f64 / rate,
                    speaker: n,
                })
            })
            .collect();
        if let Some(held) = &self.held {
            out.extend(others(held, rate));
        }
        *self.stretches = out;
        *self.heard = true;
        Ok(())
    }
}

/// A held run's voices that took no number, as stretches of "other", 0,
/// in the order of the rest (start, then speaker).
fn others(held: &pktito::Held, rate: f64) -> Vec<Stretch> {
    held.held
        .iter()
        .filter(|(_, _, s)| s.is_none())
        .map(|&(start, end, _)| Stretch {
            start: start as f64 / rate,
            end: end as f64 / rate,
            speaker: 0,
        })
        .collect()
}

/// The tokens a chunk ended with after its last sentence: the sentence it
/// ended in the middle of, its frames counted from the recording's start
/// as pk_sentences counts them; for each token, the seconds its chunk
/// started at and the frames that added, for the words' times, which stay
/// each chunk's own, and where its word ends (word_ends); and the words'
/// language, once pk_language says.
#[derive(Default)]
struct Open {
    toks: Vec<Tok>,
    at: Vec<(f64, i32)>,
    ends: Vec<f64>,
    // each token's speaker, with speakers (Heard::tokens)
    spk: Vec<i32>,
    lang: Option<String>,
    // the words so far, until pk_language names their language
    heard: Vec<String>,
}

impl Open {
    /// The open sentence as a segment, if there is one, and none open after.
    fn close(&mut self, model: &Model) -> Option<Segment> {
        if self.toks.is_empty() {
            return None;
        }
        let toks = std::mem::take(&mut self.toks);
        let at = std::mem::take(&mut self.at);
        let ends = std::mem::take(&mut self.ends);
        let spk = std::mem::take(&mut self.spk);
        Some(segment(
            model,
            &toks,
            &at,
            &ends,
            spk.first().map(|&s| s as u32),
        ))
    }

    /// How many words the open sentence has so far.
    fn words(&self, model: &Model) -> usize {
        model.words(&self.toks).len()
    }
}

/// Where each of a chunk's words ends, in seconds, for each of its tokens:
/// at its last token's end, but no later than the chunk's (stop, the end
/// of the audio it was heard in), nor than the next word's start, and no
/// earlier than its own, as pktito-c's word_ends has it. A token's length
/// is the model's guess, and a chunk's last word often runs past the chunk
/// (in 67 of a 37-minute podcast's 89 chunks, libpktito 3712e60), into the
/// next chunk's first word. A chunk's words all start inside it.
fn word_ends(model: &Model, toks: &[Tok], offset: f64, stop: f64) -> Vec<f64> {
    let frame = model.frame_seconds();
    let words = model.words(toks);
    let mut ends = vec![0.0; toks.len()];
    for (k, w) in words.iter().enumerate() {
        let s = offset + w.start as f64 * frame;
        let mut e = (offset + w.end as f64 * frame).min(stop);
        if let Some(n) = words.get(k + 1) {
            e = e.min(offset + n.start as f64 * frame);
        }
        ends[w.tok as usize..(w.tok + w.ntok) as usize].fill(e.max(s));
    }
    ends
}

/// Tokens as a segment: their text whole, each word timed in seconds (its
/// end, ends' for its first token), and whose they are, where there are
/// speakers.
fn segment(
    model: &Model,
    toks: &[Tok],
    at: &[(f64, i32)],
    ends: &[f64],
    speaker: Option<u32>,
) -> Segment {
    let frame = model.frame_seconds();
    let time = |i: usize, f: i32| at[i].0 + (f - at[i].1) as f64 * frame;
    let words: Vec<Word> = model
        .words(toks)
        .iter()
        .map(|w| {
            let (first, last) = (w.tok as usize, (w.tok + w.ntok - 1) as usize);
            Word {
                start: time(first, w.start),
                end: ends[first],
                text: model.text(&toks[first..=last]),
            }
        })
        .collect();
    Segment {
        start: words.first().map_or(0.0, |w| w.start),
        end: words.last().map_or(0.0, |w| w.end),
        text: model.text(toks),
        words,
        speaker,
    }
}

/// Where a chunk lies in its recording: starting offset seconds and base
/// frames into it (pk_chunk_out.at_frame), ending stop seconds into it;
/// done, whether it is the recording's last.
struct Place {
    offset: f64,
    base: i32,
    stop: f64,
    done: bool,
}

/// A chunk's tokens as sentences, after the tokens open before it
/// (pk_sentences): spk, each token's speaker, with speakers, a change of
/// which ends a sentence too; at, where the chunk lies in the recording.
/// The tokens after the last sentence are left open, for the next chunk.
fn sentences(
    model: &Model,
    toks: &[Tok],
    spk: Option<&[i32]>,
    at: Place,
    open: &mut Open,
) -> Vec<Segment> {
    let Place {
        offset,
        base,
        stop,
        done,
    } = at;
    open.ends.extend(word_ends(model, toks, offset, stop));
    // the chunk's frames from the recording's start, as pk_sentences counts
    // them: plus its start in whole frames (base, pk_chunk_out.at_frame)
    for t in toks {
        open.toks.push(Tok {
            frame: t.frame + base,
            ..*t
        });
        open.at.push((offset, base));
    }
    if let Some(s) = spk {
        open.spk.extend_from_slice(s);
    }
    let with = spk.is_some();
    // the words' language, for pk_sentences's rules of one language's:
    // English for a model of English alone, else pk_language's once it
    // names one
    if open.lang.is_none() {
        match crate::model::entry(&model.name()) {
            Some(e) if e.languages == ["en"] => open.lang = Some("en".into()),
            _ => {
                open.heard.extend(
                    model
                        .words(toks)
                        .iter()
                        .map(|w| model.text(&toks[w.tok as usize..(w.tok + w.ntok) as usize])),
                );
                let heard: Vec<&str> = open.heard.iter().map(|w| w.trim()).collect();
                open.lang = crate::pktito::language(&heard);
                if open.lang.is_some() {
                    open.heard = Vec::new();
                }
            }
        }
    }
    let found = model
        .sentences(
            &open.toks,
            with.then_some(open.spk.as_slice()),
            open.lang.as_deref(),
            done,
        )
        .unwrap_or_default();
    let out: Vec<Segment> = found
        .iter()
        .map(|s| {
            let r = s.first as usize..(s.first + s.n) as usize;
            let speaker = with.then(|| open.spk[s.first as usize] as u32);
            segment(
                model,
                &open.toks[r.clone()],
                &open.at[r.clone()],
                &open.ends[r],
                speaker,
            )
        })
        .collect();
    let used = found.last().map_or(0, |s| (s.first + s.n) as usize);
    open.toks.drain(..used);
    open.at.drain(..used);
    open.ends.drain(..used);
    if with {
        open.spk.drain(..used);
    }
    out
}

#[cfg(test)]
mod sent {
    use super::{Sent, SoFar, Stretch};

    fn bar(n: usize, drawn: u32) -> SoFar {
        let closed = (0..n)
            .map(|i| Stretch {
                start: i as f64,
                end: i as f64 + 0.5,
                speaker: 1,
            })
            .collect();
        SoFar {
            closed,
            open: Vec::new(),
            drawn,
        }
    }

    /// The stretches a find's caller passes on: the new ones as the bar
    /// grows, and all of them, said to be so, once it has started over,
    /// shorter than it was (341 then 325, the recording that stopped a
    /// find) or longer.
    #[test]
    fn a_bar_started_over_is_sent_whole() {
        let mut sent = Sent::default();
        // (the bar's length, the times it started over) and what goes on:
        // whether as a whole, how many, the first one's start
        for (n, drawn, again, count, first) in [
            (300, 0, false, 300, 0.0),
            (341, 0, false, 41, 300.0),
            (325, 1, true, 325, 0.0),
            (330, 1, false, 5, 325.0),
            (400, 2, true, 400, 0.0),
            (400, 2, false, 0, 0.0),
        ] {
            let b = bar(n, drawn);
            let (whole, new) = sent.more(&b);
            assert_eq!((whole, new.len()), (again, count), "{n} {drawn}");
            assert!(new.first().is_none_or(|g| g.start == first), "{n} {drawn}");
        }
    }
}

#[cfg(test)]
mod files {
    /// `PKAPP_MODEL=parakeet-tdt-0.6b-v2.pkf
    /// PKAPP_DIARIZER=nemotron-3-diarization.pkf PKAPP_SPEECH=conv2.wav
    /// cargo test speakers_turned_off_partway -- --ignored`: speakers the
    /// switch turns off once the first chunk is in leave a transcript with
    /// none and no bar, its words those of a run without speakers
    #[test]
    #[ignore]
    fn speakers_turned_off_partway() {
        use std::cell::Cell;
        let var = |k| std::path::PathBuf::from(std::env::var(k).expect(k));
        let model = crate::pktito::Model::load(&var("PKAPP_MODEL")).unwrap();
        let mut asr = crate::pktito::Asr::new(&model, super::threads_wanted()).unwrap();
        let heard = crate::pktito::Model::load(&var("PKAPP_DIARIZER")).unwrap();
        let mut diar = crate::pktito::Diar::new(&heard, 0).unwrap();
        let x = crate::decode::decode(&var("PKAPP_SPEECH")).unwrap();
        let words = |segs: &[super::Segment]| {
            segs.iter()
                .flat_map(|s| s.words.iter().map(|w| w.text.clone()))
                .collect::<Vec<_>>()
        };
        {
            let mut on = super::Speakers::new(&heard, &mut diar);
            let (with, _) =
                super::run(&model, &mut asr, &x, Some(&mut on), |_, _| {}, || false).unwrap();
            assert!(with.iter().any(|s| s.speaker.is_some()), "speakers when on");
            assert!(on.heard, "heard to its end");
        }
        let chunks = Cell::new(0);
        let mut off = super::Speakers::new(&heard, &mut diar).off_when(|| chunks.get() > 0);
        let (without, whole) = super::run(
            &model,
            &mut asr,
            &x,
            Some(&mut off),
            |_, _| chunks.set(chunks.get() + 1),
            || false,
        )
        .unwrap();
        assert!(whole && chunks.get() > 1, "{} chunks", chunks.get());
        assert!(without.iter().all(|s| s.speaker.is_none()));
        assert!(off.stretches.is_empty() && !off.heard);
        let (plain, _) = super::run(&model, &mut asr, &x, None, |_, _| {}, || false).unwrap();
        assert_eq!(words(&without), words(&plain));
    }

    /// `PKAPP_MODEL=parakeet-tdt-0.6b-v2.pkf
    /// PKAPP_DIARIZER=nemotron-3-diarization.pkf PKAPP_SPEECH=four.m4a
    /// cargo test growing_is_whole -- --ignored`: a recording transcribed as
    /// a decoder fills it (LIB-8), in pieces of uneven sizes at an uneven
    /// pace, ends with the transcript of the decoded array, sentences,
    /// words, times and speakers, and the same speakers' bar
    #[test]
    #[ignore]
    fn growing_is_whole() {
        let var = |k| std::path::PathBuf::from(std::env::var(k).expect(k));
        let model = crate::pktito::Model::load(&var("PKAPP_MODEL")).unwrap();
        let mut asr = crate::pktito::Asr::new(&model, super::threads_wanted()).unwrap();
        let heard = crate::pktito::Model::load(&var("PKAPP_DIARIZER")).unwrap();
        let mut diar = crate::pktito::Diar::new(&heard, 0).unwrap();
        let x = crate::decode::decode(&var("PKAPP_SPEECH")).unwrap();
        let json = |segs: &[super::Segment]| serde_json::to_string(segs).unwrap();
        for speakers in [false, true] {
            let (whole, bar) = {
                let mut s = super::Speakers::new(&heard, &mut diar);
                let (segs, all) = super::run(
                    &model,
                    &mut asr,
                    &x,
                    speakers.then_some(&mut s),
                    |_, _| {},
                    || false,
                )
                .unwrap();
                assert!(all);
                (segs, s.stretches)
            };
            let g = crate::pktito::Growing::new();
            g.set_estimate(x.len());
            let mut s = super::Speakers::new(&heard, &mut diar);
            let (segs, all) = std::thread::scope(|sc| {
                sc.spawn(|| {
                    // pieces of 0.1 to 9.7 s, a pause now and then
                    let (mut at, mut k) = (0usize, 7u64);
                    while at < x.len() {
                        k = k
                            .wrapping_mul(6364136223846793005)
                            .wrapping_add(1442695040888963407);
                        let n = 1_600 + (k >> 33) as usize % 155_000;
                        let to = (at + n).min(x.len());
                        g.push(&x[at..to]);
                        at = to;
                        if k >> 60 == 0 {
                            std::thread::sleep(std::time::Duration::from_millis(30));
                        }
                    }
                    g.end();
                });
                super::run_growing(
                    &model,
                    &mut asr,
                    &g,
                    speakers.then_some(&mut s),
                    |_, _| {},
                    || false,
                )
                .unwrap()
            });
            assert!(all);
            assert_eq!(json(&segs), json(&whole), "speakers {speakers}");
            if speakers {
                assert_eq!(
                    serde_json::to_string(&s.stretches).unwrap(),
                    serde_json::to_string(&bar).unwrap()
                );
            }
        }
    }

    /// `PKAPP_DIARIZER=nemotron-3-diarization.pkf PKAPP_SPEECH=conv2.wav
    /// cargo test find_in_pieces_is_whole -- --ignored`: the diarizer's rows
    /// for a recording fed in find's pieces are those for it fed whole, to
    /// the bit, so find's meter changes no speaker
    #[test]
    #[ignore]
    fn find_in_pieces_is_whole() {
        let var = |k| std::path::PathBuf::from(std::env::var(k).expect(k));
        let model = crate::pktito::Model::load(&var("PKAPP_DIARIZER")).unwrap();
        let mut diar = crate::pktito::Diar::new(&model, 0).unwrap();
        let x = crate::decode::decode(&var("PKAPP_SPEECH")).unwrap();
        let rows = |pieces: usize, diar: &mut crate::pktito::Diar| {
            diar.reset();
            let mut r = Vec::new();
            for p in x.chunks(pieces) {
                diar.feed(p, &mut r).unwrap();
            }
            diar.finish(&mut r).unwrap();
            r.iter().map(|v| v.to_bits()).collect::<Vec<u32>>()
        };
        let whole = rows(x.len(), &mut diar);
        assert!(!whole.is_empty());
        // find's own, then a tenth of a chunk, an odd size, and a sample
        // over one of the diarizer's 27.2 s chunks
        for pieces in [(x.len() / 100).max(model.rate()), 43_520, 4321, 435_201] {
            assert_eq!(rows(pieces, &mut diar), whole, "pieces of {pieces}");
        }
    }

    /// `PKAPP_DIARIZER=nemotron-3-diarization.pkf PKAPP_SPEECH=talk.mp3
    /// cargo test find_growing_is_find -- --ignored`: the speakers found
    /// while another thread pushes the recording, 400 samples at a time as
    /// Android's decoder does and slower than the diarizer hears it, so that
    /// find waits, are those found in the decoded array, to the bit. A word
    /// every 0.4 s stands in for a transcript's.
    #[test]
    #[ignore]
    fn find_growing_is_find() {
        use super::{Segment, Word};
        let var = |k| std::path::PathBuf::from(std::env::var(k).expect(k));
        let model = crate::pktito::Model::load(&var("PKAPP_DIARIZER")).unwrap();
        let mut diar = crate::pktito::Diar::new(&model, 0).unwrap();
        let x = crate::decode::decode(&var("PKAPP_SPEECH")).unwrap();
        let secs = x.len() as f64 / model.rate() as f64;
        let words = (0..(secs / 0.4) as usize)
            .map(|i| Word {
                start: i as f64 * 0.4,
                end: i as f64 * 0.4 + 0.3,
                text: "w".into(),
            })
            .collect();
        let segments = vec![Segment {
            start: 0.0,
            end: secs,
            text: String::new(),
            words,
            speaker: None,
        }];
        let json = |r: (Vec<Segment>, Vec<super::Stretch>)| serde_json::to_string(&r).unwrap();
        let whole = json(super::find(&model, &mut diar, &x, segments.clone(), |_, _| {}).unwrap());
        let g = crate::pktito::Growing::new();
        let (mut calls, mut last) = (0, 0.0);
        let streamed = std::thread::scope(|sc| {
            sc.spawn(|| {
                g.set_estimate(x.len());
                for (i, p) in x.chunks(400).enumerate() {
                    g.push(p);
                    // 4 s of it every 20 ms: 200 times real time
                    if i % 160 == 159 {
                        std::thread::sleep(std::time::Duration::from_millis(20));
                    }
                }
                g.end();
            });
            super::find_growing(&model, &mut diar, &g, segments, |done, _| {
                calls += 1;
                last = done;
            })
            .unwrap()
        });
        assert_eq!(json(streamed), whole);
        // the held run gives its rows a 27.2 s step at a time
        let steps = (secs / 27.2) as usize;
        assert!(
            calls >= (steps / 2).min(50) && last == 1.0,
            "{calls} calls, last {last}"
        );
    }

    /// `PKAPP_DIARIZER=nemotron-3-diarization.pkf PKAPP_SPEECH=talk.mp3
    /// cargo test find_as_it_goes_is_found -- --ignored`: the bar find shows
    /// as it goes is the end's: each stretch it gave as ended is one of the
    /// end's, its speaker numbered the same, and each going is the start of
    /// one. A word every 0.4 s stands in for a transcript's. Of a recording
    /// where no one is held or joined (talk.mp3): where the held run takes a
    /// voice out later, the rows from before its first word are heard again
    /// and the bar drawn again from them, and a join at the end renumbers.
    #[test]
    #[ignore]
    fn find_as_it_goes_is_found() {
        use super::{Segment, Stretch, Word};
        let var = |k| std::path::PathBuf::from(std::env::var(k).expect(k));
        let model = crate::pktito::Model::load(&var("PKAPP_DIARIZER")).unwrap();
        let mut diar = crate::pktito::Diar::new(&model, 0).unwrap();
        let x = crate::decode::decode(&var("PKAPP_SPEECH")).unwrap();
        let secs = x.len() as f64 / model.rate() as f64;
        let words = (0..(secs / 0.4) as usize)
            .map(|i| Word {
                start: i as f64 * 0.4,
                end: i as f64 * 0.4 + 0.3,
                text: "w".into(),
            })
            .collect();
        let segments = vec![Segment {
            start: 0.0,
            end: secs,
            text: String::new(),
            words,
            speaker: None,
        }];
        let mut seen: Vec<(Vec<Stretch>, Vec<Stretch>)> = Vec::new();
        let (_, end) = super::find(&model, &mut diar, &x, segments, |_, bar| {
            seen.push((bar.closed.clone(), bar.open.clone()))
        })
        .unwrap();
        let key = |g: &Stretch| (g.start.to_bits(), g.end.to_bits(), g.speaker);
        let all: std::collections::HashSet<_> = end.iter().map(key).collect();
        let closed = &seen.last().unwrap().0;
        assert!(closed.len() > 10, "{} ended", closed.len());
        for g in closed {
            assert!(
                all.contains(&key(g)),
                "{} to {}, {}",
                g.start,
                g.end,
                g.speaker
            );
        }
        for g in seen.iter().flat_map(|(_, open)| open) {
            assert!(
                end.iter()
                    .any(|e| e.start == g.start && e.speaker == g.speaker && e.end >= g.end),
                "going {} to {}, {}",
                g.start,
                g.end,
                g.speaker
            );
        }
        let speakers = |v: &[Stretch]| {
            let mut s: Vec<u32> = v.iter().map(|g| g.speaker).collect();
            s.sort();
            s.dedup();
            s
        };
        println!(
            "{} calls; {} ended by the last, of {}; speakers {:?} of {:?}",
            seen.len(),
            closed.len(),
            end.len(),
            speakers(closed),
            speakers(&end)
        );
    }
}
