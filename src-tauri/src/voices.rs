//! Speakers recognized across recordings (PKT-48): a person named in one
//! transcript is proposed by name in the next where they speak.
//!
//! Once speakers are found, each speaker is heard in a few clean clips
//! (libpktito's pk_voice_clips: 4 s of their speech no one else talks
//! over, at most eight), each clip made a speaker embedding (pk_embed_run),
//! and the embeddings kept beside the transcript, with one short clip of
//! the speaker's audio to play: naming needs neither the recording again.
//!
//! With it turned on (asked once, at the first rename), every speaker is
//! saved: as a person, by name, once a speaker is named, and until then as
//! one of the Others. A new speaker is matched against the named people
//! alone (pk_voice_name, whose rule and cutoff are libpktito's
//! docs/VOICES.md), and the person found is given as the speaker's name
//! outright, marked as proposed so that the window offers "Not {name}". A
//! "Not" is kept with the speaker, who is not proposed as that person
//! again.
//!
//! All of it is in the app's data folder, which backs up as the
//! transcripts do: voices/index.json (the people), voices/people/<id>.wav
//! (each one's clip), voices/heard/<transcript>.json and
//! voices/heard/<transcript>.<n>.wav (each transcript's speakers).

use crate::pktito::{self, Embed, SpkSeg};
use crate::recent;
use crate::transcribe::Stretch;
use serde::{Deserialize, Serialize};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::Mutex;

/// The clips a speaker is heard in: what the rule was measured with.
pub const MAX_CLIPS: usize = 8;
/// 16 kHz, the diarizer's and the embedder's rate.
const RATE: usize = 16000;
/// A clip the embedder hears, as pk_voice_clips picks them.
const CLIP: usize = 4 * RATE;
/// The clip kept to play: up to 6 s of the speaker, from their first clean
/// clip on, within its stretch.
const PLAY: usize = 6 * RATE;

/// Every read-change-write of the voices' files, and of a transcript's
/// names from here, is under this lock.
static LOCK: Mutex<()> = Mutex::new(());

/// The people saved, and whether recognizing speakers is on.
#[derive(Clone, Default, Serialize, Deserialize)]
pub struct Store {
    /// None until asked; then the answer.
    #[serde(default)]
    pub on: Option<bool>,
    #[serde(default)]
    pub people: Vec<Person>,
}

#[derive(Clone, Serialize, Deserialize)]
pub struct Person {
    pub id: String,
    /// "" for one of the Others: saved, not named.
    pub name: String,
    /// The embedding a new speaker is matched against: their first clip's
    /// (pk_voice_profile), as the test that set the cutoff saved people.
    pub profile: Vec<f32>,
    /// The transcript and speaker they were saved from.
    pub from: String,
    pub speaker: u32,
    /// When, in seconds since 1970.
    pub made: u64,
}

/// One speaker of a transcript.
#[derive(Clone, Default, Serialize, Deserialize)]
pub struct Voice {
    pub speaker: u32,
    /// Their clean clips' embeddings, in the order heard.
    pub clips: Vec<Vec<f32>>,
    /// Whether a clip to play was kept (heard/<transcript>.<n>.wav).
    pub audio: bool,
    /// The person, named or one of the Others, they were saved as or found
    /// to be.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub person: Option<String>,
    /// Whether the person's name was proposed, not given by hand.
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub proposed: bool,
    /// The people they were said not to be.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub not: Vec<String>,
}

#[derive(Clone, Default, Serialize, Deserialize)]
pub struct Heard {
    pub voices: Vec<Voice>,
}

/// A transcript's names as the voices changed them, for the window: the
/// whole list, and the speakers whose names are proposed.
#[derive(Clone, Serialize)]
pub struct Renamed {
    pub recent: String,
    pub names: Vec<String>,
    pub proposed: Vec<u32>,
}

fn root(data: &Path) -> PathBuf {
    data.join("voices")
}

fn heard_file(data: &Path, id: &str) -> PathBuf {
    root(data).join("heard").join(format!("{id}.json"))
}

pub fn heard_wav(data: &Path, id: &str, speaker: u32) -> PathBuf {
    root(data).join("heard").join(format!("{id}.{speaker}.wav"))
}

pub fn person_wav(data: &Path, id: &str) -> PathBuf {
    root(data).join("people").join(format!("{id}.wav"))
}

/// A transcript's trouble in this module's words.
fn said(p: crate::strings::Problem) -> String {
    format!("{}: {}", p.key, p.detail)
}

pub fn load_store(data: &Path) -> Store {
    fs::read(root(data).join("index.json"))
        .ok()
        .and_then(|b| serde_json::from_slice(&b).ok())
        .unwrap_or_default()
}

fn save_store(data: &Path, s: &Store) -> Result<(), String> {
    write(
        &root(data).join("index.json"),
        &serde_json::to_vec(s).unwrap(),
    )
}

pub fn load_heard(data: &Path, id: &str) -> Option<Heard> {
    fs::read(heard_file(data, id))
        .ok()
        .and_then(|b| serde_json::from_slice(&b).ok())
}

fn save_heard(data: &Path, id: &str, h: &Heard) -> Result<(), String> {
    write(&heard_file(data, id), &serde_json::to_vec(h).unwrap())
}

/// Written under another name and renamed into place.
fn write(p: &Path, b: &[u8]) -> Result<(), String> {
    if let Some(d) = p.parent() {
        fs::create_dir_all(d).map_err(|e| e.to_string())?;
    }
    let tmp = p.with_extension("part");
    fs::write(&tmp, b).map_err(|e| e.to_string())?;
    fs::rename(&tmp, p).map_err(|e| e.to_string())
}

/// The stretches as libpktito takes them, in samples; "other" (0), a held
/// voice's, kept, as it is someone else's speech.
fn segs(stretches: &[Stretch]) -> Vec<SpkSeg> {
    stretches
        .iter()
        .map(|g| SpkSeg {
            start: (g.start * RATE as f64).round() as i64,
            end: (g.end * RATE as f64).round() as i64,
            speaker: g.speaker as i32,
        })
        .collect()
}

/// What hearing a transcript's speakers needs of its recording, cut on the
/// job's thread so that the recording need not be kept: each speaker's
/// clips' samples and the samples of the clip to play.
pub struct Cut {
    pub speakers: Vec<(u32, Vec<Vec<f32>>, Vec<f32>)>,
}

/// Each numbered speaker's clips in x, 16 kHz mono, from the transcript's
/// stretches.
pub fn cut(x: &[f32], stretches: &[Stretch]) -> Cut {
    let s = segs(stretches);
    let mut who: Vec<u32> = stretches
        .iter()
        .map(|g| g.speaker)
        .filter(|&n| n > 0)
        .collect();
    who.sort_unstable();
    who.dedup();
    let mut speakers = Vec::new();
    for n in who {
        let starts = pktito::voice_clips(&s, n as i32, MAX_CLIPS);
        let clips: Vec<Vec<f32>> = starts
            .iter()
            .filter_map(|&a| x.get(a as usize..a as usize + CLIP).map(|c| c.to_vec()))
            .collect();
        // to play: from the first clip, on to the end of its stretch
        let play = starts
            .first()
            .map(|&a| {
                let end = s
                    .iter()
                    .filter(|g| g.speaker == n as i32 && g.start <= a && g.end > a)
                    .map(|g| g.end)
                    .max()
                    .unwrap_or(a + CLIP as i64);
                let b = (end as usize).min(a as usize + PLAY).min(x.len());
                x.get(a as usize..b).map(|c| c.to_vec()).unwrap_or_default()
            })
            .unwrap_or_default();
        speakers.push((n, clips, play));
    }
    Cut { speakers }
}

/// The clips embedded and kept for transcript id, with each speaker's clip
/// to play; then, where recognizing speakers is on, each saved or
/// recognized (settle). The transcript's names as that changed them.
pub fn hear(data: &Path, id: &str, c: Cut, e: &mut Embed) -> Result<Option<Renamed>, String> {
    let mut voices = Vec::new();
    for (n, clips, play) in c.speakers {
        let mut emb = Vec::new();
        for clip in &clips {
            emb.push(e.run(clip)?);
        }
        let audio = !play.is_empty()
            && crate::audio::save(
                &root(data).join("heard"),
                &format!("{id}.{n}"),
                &play,
                RATE as u32,
            )
            .is_ok();
        voices.push(Voice {
            speaker: n,
            clips: emb,
            audio,
            ..Default::default()
        });
    }
    let _g = LOCK.lock().unwrap();
    save_heard(data, id, &Heard { voices })?;
    let store = load_store(data);
    if store.on != Some(true) {
        return Ok(None);
    }
    settle(data, id)
}

/// Transcript id's speakers who are no one yet: each one recognized as a
/// named person, their name given as proposed, or else saved as one of
/// the Others. Under LOCK. The names as changed, if they did.
fn settle(data: &Path, id: &str) -> Result<Option<Renamed>, String> {
    let Some(mut h) = load_heard(data, id) else {
        return Ok(None);
    };
    let Ok(mut t) = recent::load(data, id) else {
        return Ok(None);
    };
    let mut store = load_store(data);
    let mut changed = false;
    for v in h.voices.iter_mut() {
        if v.clips.is_empty() {
            continue;
        }
        let named_by_hand = !name_of(&t.names, v.speaker).is_empty() && v.person.is_none();
        if named_by_hand {
            // named before recognizing was on: saved as who they were named
            link_named(
                data,
                &mut store,
                id,
                v,
                name_of(&t.names, v.speaker).to_string(),
            );
            continue;
        }
        let other = v
            .person
            .as_ref()
            .and_then(|p| store.people.iter().find(|q| &q.id == p))
            .is_none_or(|q| q.name.is_empty());
        if !other {
            continue;
        }
        if let Some(p) = recognize(&store, v) {
            let name = store.people[p].name.clone();
            // an Other of their own, now someone: let go
            if let Some(o) = v.person.take() {
                drop_person(data, &mut store, &o);
            }
            v.person = Some(store.people[p].id.clone());
            v.proposed = true;
            set_name(&mut t.names, v.speaker, &name);
            changed = true;
        } else if v.person.is_none() {
            v.person = Some(save_person(data, &mut store, id, v, String::new())?);
        }
    }
    save_store(data, &store)?;
    save_heard(data, id, &h)?;
    if changed {
        recent::replace(data, &t).map_err(said)?;
    }
    Ok(changed.then(|| renamed(id, &t.names, &h)))
}

fn renamed(id: &str, names: &[String], h: &Heard) -> Renamed {
    Renamed {
        recent: id.to_string(),
        names: names.to_vec(),
        proposed: h
            .voices
            .iter()
            .filter(|v| v.proposed)
            .map(|v| v.speaker)
            .collect(),
    }
}

fn name_of(names: &[String], n: u32) -> &str {
    names
        .get(n as usize - 1)
        .map(|s| s.trim())
        .unwrap_or_default()
}

fn set_name(names: &mut Vec<String>, n: u32, name: &str) {
    while names.len() < n as usize {
        names.push(String::new());
    }
    names[n as usize - 1] = name.to_string();
}

/// The named person v is, by pk_voice_name, among those v was not said not
/// to be.
fn recognize(store: &Store, v: &Voice) -> Option<usize> {
    let dim = v.clips.first()?.len();
    let cands: Vec<usize> = store
        .people
        .iter()
        .enumerate()
        .filter(|(_, p)| !p.name.is_empty() && !v.not.contains(&p.id) && p.profile.len() == dim)
        .map(|(i, _)| i)
        .collect();
    let profiles: Vec<&[f32]> = cands
        .iter()
        .map(|&i| store.people[i].profile.as_slice())
        .collect();
    pktito::voice_name(&v.clips, &profiles, dim).map(|k| cands[k])
}

fn save_person(
    data: &Path,
    store: &mut Store,
    from: &str,
    v: &Voice,
    name: String,
) -> Result<String, String> {
    let id = loop {
        let id = recent::new_id();
        if !store.people.iter().any(|p| p.id == id) {
            break id;
        }
        std::thread::sleep(std::time::Duration::from_millis(1));
    };
    let dim = v.clips[0].len();
    let profile = pktito::voice_profile(&v.clips[..1], dim);
    if v.audio {
        let dst = person_wav(data, &id);
        if let Some(d) = dst.parent() {
            fs::create_dir_all(d).map_err(|e| e.to_string())?;
        }
        let _ = fs::copy(heard_wav(data, from, v.speaker), dst);
    }
    store.people.push(Person {
        id: id.clone(),
        name,
        profile,
        from: from.to_string(),
        speaker: v.speaker,
        made: recent::now(),
    });
    Ok(id)
}

fn drop_person(data: &Path, store: &mut Store, id: &str) {
    store.people.retain(|p| p.id != id);
    let _ = fs::remove_file(person_wav(data, id));
}

/// v given name by hand: linked to the named person of that name, or the
/// Other they were saved as given it, or saved anew by it.
fn link_named(data: &Path, store: &mut Store, from: &str, v: &mut Voice, name: String) {
    let same = |p: &Person| p.name.trim().to_lowercase() == name.trim().to_lowercase();
    let was = v.person.take();
    let was_other = was
        .as_ref()
        .and_then(|w| store.people.iter().find(|p| &p.id == w))
        .is_some_and(|p| p.name.is_empty());
    if let Some(p) = store.people.iter().find(|p| !p.name.is_empty() && same(p)) {
        v.person = Some(p.id.clone());
        if let Some(w) = was.filter(|_| was_other) {
            drop_person(data, store, &w);
        }
    } else if let Some(w) = was.clone().filter(|_| was_other) {
        if let Some(p) = store.people.iter_mut().find(|p| p.id == w) {
            p.name = name;
        }
        v.person = Some(w);
    } else {
        if let Some(w) = was {
            // named someone else than the person proposed: not them
            if !v.not.contains(&w) {
                v.not.push(w);
            }
        }
        v.person = save_person(data, store, from, v, name).ok();
    }
    v.proposed = false;
}

/// The window's names for transcript id, old to new: each speaker renamed
/// by hand linked to the person of that name (link_named), a speaker whose
/// name was taken away left as one of the Others. Then the named people
/// proposed wherever else they are recognized (spread). The transcripts
/// whose names that changed, this one's left out: the window has it.
pub fn renamed_by_hand(
    data: &Path,
    id: &str,
    old: &[String],
    new: &[String],
) -> Result<Vec<Renamed>, String> {
    let _g = LOCK.lock().unwrap();
    let mut store = load_store(data);
    if store.on != Some(true) {
        return Ok(Vec::new());
    }
    let Some(mut h) = load_heard(data, id) else {
        return Ok(Vec::new());
    };
    let mut any = false;
    for v in h.voices.iter_mut().filter(|v| !v.clips.is_empty()) {
        let (a, b) = (name_of(old, v.speaker), name_of(new, v.speaker));
        if a == b {
            continue;
        }
        any = true;
        if b.is_empty() {
            // back to "Speaker n": no one named, saved as an Other
            if let Some(w) = v.person.take() {
                if store.people.iter().any(|p| p.id == w && !p.name.is_empty())
                    && !v.not.contains(&w)
                {
                    v.not.push(w);
                }
            }
            v.proposed = false;
            v.person = save_person(data, &mut store, id, v, String::new()).ok();
        } else {
            link_named(data, &mut store, id, v, b.to_string());
        }
    }
    if !any {
        return Ok(Vec::new());
    }
    save_store(data, &store)?;
    save_heard(data, id, &h)?;
    spread(data, Some(id))
}

/// Every transcript's speakers who are no one yet, or one of the Others,
/// recognized again, as the named people have changed; skip's left out.
fn spread(data: &Path, skip: Option<&str>) -> Result<Vec<Renamed>, String> {
    let mut out = Vec::new();
    for item in recent::list(data) {
        if Some(item.id.as_str()) == skip {
            continue;
        }
        if let Some(r) = settle(data, &item.id)? {
            out.push(r);
        }
    }
    Ok(out)
}

/// Turned on or off, as the window's ask was answered. On, every
/// transcript's speakers already heard are saved and recognized.
pub fn set_on(data: &Path, on: bool) -> Result<Vec<Renamed>, String> {
    let _g = LOCK.lock().unwrap();
    let mut store = load_store(data);
    store.on = Some(on);
    save_store(data, &store)?;
    if !on {
        return Ok(Vec::new());
    }
    spread(data, None)
}

/// "Not {name}": speaker n of transcript id is not the person proposed;
/// their name taken away, saved as one of the Others, and recognized again
/// among the rest. The names as changed.
pub fn not(data: &Path, id: &str, n: u32) -> Result<Option<Renamed>, String> {
    let _g = LOCK.lock().unwrap();
    let Some(mut h) = load_heard(data, id) else {
        return Ok(None);
    };
    let Ok(mut t) = recent::load(data, id) else {
        return Ok(None);
    };
    let Some(v) = h.voices.iter_mut().find(|v| v.speaker == n) else {
        return Ok(None);
    };
    if let Some(w) = v.person.take() {
        if !v.not.contains(&w) {
            v.not.push(w);
        }
    }
    v.proposed = false;
    set_name(&mut t.names, n, "");
    save_heard(data, id, &h)?;
    recent::replace(data, &t).map_err(said)?;
    // recognized again among the rest, or saved as an Other
    let again = settle(data, id)?;
    let h = load_heard(data, id).unwrap_or_default();
    let t = recent::load(data, id).map_err(said)?;
    Ok(Some(again.unwrap_or_else(|| renamed(id, &t.names, &h))))
}

/// A proposed name kept: speaker n's no longer marked as proposed.
pub fn keep(data: &Path, id: &str) -> Result<(), String> {
    let _g = LOCK.lock().unwrap();
    let Some(mut h) = load_heard(data, id) else {
        return Ok(());
    };
    h.voices.iter_mut().for_each(|v| v.proposed = false);
    save_heard(data, id, &h)
}

/// Which of transcript id's speakers have proposed names.
pub fn proposed(data: &Path, id: &str) -> Vec<u32> {
    load_heard(data, id)
        .map(|h| {
            h.voices
                .iter()
                .filter(|v| v.proposed)
                .map(|v| v.speaker)
                .collect()
        })
        .unwrap_or_default()
}

/// A person for the Speakers screen.
#[derive(Clone, Serialize)]
pub struct Listed {
    pub id: String,
    pub name: String,
    pub made: u64,
    /// The transcripts on the recent list they speak in.
    pub transcripts: usize,
    pub audio: bool,
    /// The file of the transcript they were saved from, while it is on the
    /// recent list: what an Other is told apart by.
    pub file: String,
}

/// The people, named first by name, then the Others, newest first; and
/// whether recognizing is on (None: not asked).
pub fn list(data: &Path) -> (Option<bool>, Vec<Listed>) {
    let store = load_store(data);
    let items = recent::list(data);
    let ids: Vec<String> = items.iter().map(|i| i.id.clone()).collect();
    let heard: Vec<Heard> = ids.iter().filter_map(|i| load_heard(data, i)).collect();
    let mut out: Vec<Listed> = store
        .people
        .iter()
        .map(|p| Listed {
            id: p.id.clone(),
            name: p.name.clone(),
            made: p.made,
            transcripts: heard
                .iter()
                .filter(|h| h.voices.iter().any(|v| v.person.as_deref() == Some(&p.id)))
                .count(),
            audio: person_wav(data, &p.id).is_file(),
            file: items
                .iter()
                .find(|i| i.id == p.from)
                .map(|i| i.name.clone())
                .unwrap_or_default(),
        })
        .collect();
    out.sort_by(|a, b| match (a.name.is_empty(), b.name.is_empty()) {
        (false, false) => a.name.to_lowercase().cmp(&b.name.to_lowercase()),
        (true, true) => b.made.cmp(&a.made),
        (x, _) => x.cmp(&!x),
    });
    (store.on, out)
}

/// A person renamed on the Speakers screen (an Other named), and every
/// transcript where they are named or proposed given the new name; then
/// the named people recognized again elsewhere. To another person's name,
/// the two are one: the other kept, this one's speakers moved to them.
pub fn rename_person(data: &Path, pid: &str, name: &str) -> Result<Vec<Renamed>, String> {
    let _g = LOCK.lock().unwrap();
    let mut store = load_store(data);
    let mut name = name.trim().to_string();
    let Some(i) = store.people.iter().position(|p| p.id == pid) else {
        return Ok(Vec::new());
    };
    let into = store
        .people
        .iter()
        .find(|p| p.id != pid && !p.name.is_empty() && p.name.to_lowercase() == name.to_lowercase())
        .map(|p| (p.id.clone(), p.name.clone()));
    let to = match into {
        // their name as it was given first
        Some((o, n)) => {
            drop_person(data, &mut store, pid);
            name = n;
            o
        }
        None => {
            store.people[i].name = name.clone();
            pid.to_string()
        }
    };
    save_store(data, &store)?;
    let mut out = Vec::new();
    for item in recent::list(data) {
        let Some(mut h) = load_heard(data, &item.id) else {
            continue;
        };
        let Ok(mut t) = recent::load(data, &item.id) else {
            continue;
        };
        let mut changed = false;
        for v in h.voices.iter_mut() {
            if v.person.as_deref() == Some(pid) {
                v.person = Some(to.clone());
                if !name.is_empty() {
                    set_name(&mut t.names, v.speaker, &name);
                    changed = true;
                }
            }
        }
        if changed {
            save_heard(data, &item.id, &h)?;
            recent::replace(data, &t).map_err(said)?;
            out.push(renamed(&item.id, &t.names, &h));
        }
    }
    let more = spread(data, None)?;
    for r in more {
        out.retain(|o| o.recent != r.recent);
        out.push(r);
    }
    Ok(out)
}

/// A person let go: their clip and profile; the speakers they were linked
/// to keep the names they have, as text, and are no one's.
pub fn delete_person(data: &Path, pid: &str) -> Result<(), String> {
    let _g = LOCK.lock().unwrap();
    let mut store = load_store(data);
    drop_person(data, &mut store, pid);
    save_store(data, &store)?;
    for item in recent::list(data) {
        if let Some(mut h) = load_heard(data, &item.id) {
            let mut changed = false;
            for v in h.voices.iter_mut() {
                if v.person.as_deref() == Some(pid) {
                    v.person = None;
                    v.proposed = false;
                    changed = true;
                }
                if let Some(k) = v.not.iter().position(|w| w == pid) {
                    v.not.remove(k);
                    changed = true;
                }
            }
            if changed {
                save_heard(data, &item.id, &h)?;
            }
        }
    }
    Ok(())
}

/// Every saved voice let go: the people, and each transcript's clips and
/// embeddings. Whether recognizing is on stays as it was answered.
pub fn delete_all(data: &Path) -> Result<(), String> {
    let _g = LOCK.lock().unwrap();
    let on = load_store(data).on;
    let _ = fs::remove_dir_all(root(data));
    save_store(
        data,
        &Store {
            on,
            people: Vec::new(),
        },
    )
}

/// The voices of transcripts no longer on the recent list let go: each
/// one's embeddings and clips to play. The people stay.
pub fn prune(data: &Path) {
    let _g = LOCK.lock().unwrap();
    let keep: Vec<String> = recent::list(data).into_iter().map(|i| i.id).collect();
    let Ok(rd) = fs::read_dir(root(data).join("heard")) else {
        return;
    };
    for e in rd.flatten() {
        let name = e.file_name().to_string_lossy().into_owned();
        let id = name.split('.').next().unwrap_or_default();
        if !keep.iter().any(|k| k == id) {
            let _ = fs::remove_file(e.path());
        }
    }
}

/// Whether transcript id's speakers have been heard.
pub fn has_heard(data: &Path, id: &str) -> bool {
    heard_file(data, id).is_file()
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A unit vector near axis k (cosine c with it), the rest along axis 5.
    fn near(k: usize, c: f32) -> Vec<f32> {
        let mut v = vec![0f32; 8];
        v[k] = c;
        v[5] = (1.0 - c * c).sqrt();
        v
    }

    /// The cost of hearing a transcript's speakers: VOICES_WAV, a 16 kHz
    /// mono WAV, with VOICES_TURNS, pktito-c speakers' "start end speaker"
    /// lines, through cut and hear with PKTITO_EMBEDDER's model.
    ///
    ///     VOICES_WAV=… VOICES_TURNS=… PKTITO_EMBEDDER=… \
    ///       cargo test --release --lib voices::tests::measure -- --ignored --nocapture
    #[test]
    #[ignore]
    fn measure() {
        let get = |k: &str| PathBuf::from(std::env::var_os(k).unwrap_or_else(|| panic!("{k}")));
        let x = crate::decode::decode(&get("VOICES_WAV")).unwrap();
        let st: Vec<Stretch> = fs::read_to_string(get("VOICES_TURNS"))
            .unwrap()
            .lines()
            .filter_map(|l| {
                let p: Vec<&str> = l.split_whitespace().collect();
                Some(Stretch {
                    start: p.first()?.parse().ok()?,
                    end: p.get(1)?.parse().ok()?,
                    speaker: p.get(2)?.parse::<u32>().ok()? + 1,
                })
            })
            .collect();
        let m = pktito::Model::load(&get("PKTITO_EMBEDDER")).unwrap();
        let data = tmp("measure");
        for threads in [1, 2, 4] {
            let mut e = Embed::new(&m, threads).unwrap();
            let t = std::time::Instant::now();
            let c = cut(&x, &st);
            let clips: usize = c.speakers.iter().map(|s| s.1.len()).sum();
            let n = c.speakers.len();
            let cut_s = t.elapsed().as_secs_f64();
            hear(&data, "1", c, &mut e).unwrap();
            println!(
                "{threads} threads: {:.0} min of audio, {n} speakers, {clips} clips: cut {cut_s:.3} s, all {:.3} s",
                x.len() as f64 / RATE as f64 / 60.0,
                t.elapsed().as_secs_f64()
            );
        }
        let _ = fs::remove_dir_all(&data);
    }

    /// Two recordings end to end: VOICES_A and VOICES_B, each a path
    /// without its extension to a 16 kHz WAV and pktito-c speakers' turns
    /// (.wav, .tsv); VOICES_NAMES, "n=Name,..." for A's speakers. A heard
    /// and named, then B heard: B's names as proposed.
    #[test]
    #[ignore]
    fn two_recordings() {
        let get = |k: &str| std::env::var(k).unwrap_or_else(|_| panic!("{k}"));
        let read = |p: &str| {
            let x = crate::decode::decode(Path::new(&format!("{p}.wav"))).unwrap();
            let st: Vec<Stretch> = fs::read_to_string(format!("{p}.tsv"))
                .unwrap()
                .lines()
                .filter_map(|l| {
                    let p: Vec<&str> = l.split_whitespace().collect();
                    Some(Stretch {
                        start: p.first()?.parse().ok()?,
                        end: p.get(1)?.parse().ok()?,
                        speaker: p.get(2)?.parse().ok()?,
                    })
                })
                .collect();
            (x, st)
        };
        let m = pktito::Model::load(Path::new(&get("PKTITO_EMBEDDER"))).unwrap();
        let mut e = Embed::new(&m, 2).unwrap();
        let data = tmp("two");
        set_on(&data, true).unwrap();
        let (a, b) = (get("VOICES_A"), get("VOICES_B"));
        let (xa, sa) = read(&a);
        transcript(&data, "1", &a, 8);
        hear(&data, "1", cut(&xa, &sa), &mut e).unwrap();
        let mut names = vec![String::new(); 8];
        for kv in get("VOICES_NAMES").split(',') {
            let (n, name) = kv.split_once('=').unwrap();
            names[n.parse::<usize>().unwrap() - 1] = name.to_string();
        }
        renamed_by_hand(&data, "1", &vec![String::new(); 8], &names).unwrap();
        let (xb, sb) = read(&b);
        transcript(&data, "2", &b, 8);
        let r = hear(&data, "2", cut(&xb, &sb), &mut e).unwrap();
        println!("B: {:?}", r.map(|r| (r.names, r.proposed)));
        let s = load_store(&data);
        println!(
            "saved: {} named, {} others",
            s.people.iter().filter(|p| !p.name.is_empty()).count(),
            s.people.iter().filter(|p| p.name.is_empty()).count()
        );
        let _ = fs::remove_dir_all(&data);
    }

    fn voice(n: u32, k: usize) -> Voice {
        Voice {
            speaker: n,
            clips: vec![near(k, 0.9), near(k, 0.9), near(k, 0.9)],
            audio: false,
            ..Default::default()
        }
    }

    fn transcript(data: &Path, id: &str, path: &str, speakers: u32) {
        let t = recent::Transcript {
            item: recent::Item {
                id: id.into(),
                path: PathBuf::from(path),
                name: path.into(),
                duration: 1.0,
                finished: 0,
                took: 0.0,
                transcribed: 0.0,
                model: String::new(),
                fps: 0.0,
                size: 0,
                modified: 0,
            },
            peaks: Vec::new(),
            segments: Vec::new(),
            names: vec![String::new(); speakers as usize],
            stretches: Vec::new(),
            diarizer: "d".into(),
            hidden: false,
        };
        recent::add(data, &t).unwrap();
    }

    fn tmp(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("pktito-voices-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    /// Named in one transcript, proposed in the next; "Not" takes the
    /// name away for good, and the speaker is saved as an Other.
    #[test]
    fn named_then_proposed_then_not() {
        let data = tmp("flow");
        transcript(&data, "1", "/a.wav", 2);
        save_heard(
            &data,
            "1",
            &Heard {
                voices: vec![voice(1, 0), voice(2, 1)],
            },
        )
        .unwrap();
        set_on(&data, true).unwrap();
        // both saved as Others
        assert_eq!(load_store(&data).people.len(), 2);
        let names = vec!["Kara".to_string(), String::new()];
        renamed_by_hand(&data, "1", &[String::new(), String::new()], &names).unwrap();
        let s = load_store(&data);
        assert_eq!(s.people.len(), 2, "the Other named, not a new person");
        assert!(s.people.iter().any(|p| p.name == "Kara"));
        let mut t = recent::load(&data, "1").unwrap();
        t.names = names;
        recent::replace(&data, &t).unwrap();

        // a second transcript: speaker 2 is Kara's voice, speaker 1 a stranger
        transcript(&data, "2", "/b.wav", 2);
        save_heard(
            &data,
            "2",
            &Heard {
                voices: vec![voice(1, 3), voice(2, 0)],
            },
        )
        .unwrap();
        let r = {
            let _g = LOCK.lock().unwrap();
            settle(&data, "2").unwrap().unwrap()
        };
        assert_eq!(r.names, vec!["".to_string(), "Kara".to_string()]);
        assert_eq!(r.proposed, vec![2]);
        assert_eq!(proposed(&data, "2"), vec![2]);

        // Not Kara: no name, not proposed again, saved as an Other
        let r = not(&data, "2", 2).unwrap().unwrap();
        assert_eq!(name_of(&r.names, 2), "");
        assert!(r.proposed.is_empty());
        let h = load_heard(&data, "2").unwrap();
        let v = h.voices.iter().find(|v| v.speaker == 2).unwrap();
        let kara = load_store(&data)
            .people
            .iter()
            .find(|p| p.name == "Kara")
            .unwrap()
            .id
            .clone();
        assert_eq!(v.not, vec![kara]);
        assert!(v.person.is_some());
        let _ = fs::remove_dir_all(&data);
    }

    /// Off, or not yet asked, nothing is saved.
    #[test]
    fn nothing_saved_unasked() {
        let data = tmp("off");
        transcript(&data, "1", "/a.wav", 1);
        save_heard(
            &data,
            "1",
            &Heard {
                voices: vec![voice(1, 0)],
            },
        )
        .unwrap();
        let r = renamed_by_hand(&data, "1", &[String::new()], &["Kara".into()]).unwrap();
        assert!(r.is_empty());
        assert!(load_store(&data).people.is_empty());
        set_on(&data, false).unwrap();
        assert!(load_store(&data).people.is_empty());
        let _ = fs::remove_dir_all(&data);
    }

    /// Renamed on the Speakers screen, every transcript they are in says
    /// so; to another person's name, the two are one.
    #[test]
    fn renamed_person_renames_transcripts() {
        let data = tmp("rename");
        transcript(&data, "1", "/a.wav", 1);
        save_heard(
            &data,
            "1",
            &Heard {
                voices: vec![voice(1, 0)],
            },
        )
        .unwrap();
        transcript(&data, "2", "/b.wav", 1);
        save_heard(
            &data,
            "2",
            &Heard {
                voices: vec![voice(1, 1)],
            },
        )
        .unwrap();
        set_on(&data, true).unwrap();
        let s = load_store(&data);
        assert_eq!(s.people.len(), 2);
        let other = s.people.iter().find(|p| p.from == "2").unwrap().id.clone();
        let r = rename_person(&data, &other, "Scott").unwrap();
        assert_eq!(r.len(), 1);
        assert_eq!(recent::load(&data, "2").unwrap().names, vec!["Scott"]);
        let first = load_store(&data)
            .people
            .iter()
            .find(|p| p.from == "1")
            .unwrap()
            .id
            .clone();
        rename_person(&data, &first, "scott").unwrap();
        let s = load_store(&data);
        assert_eq!(s.people.len(), 1, "two people of one name are one");
        assert_eq!(recent::load(&data, "1").unwrap().names, vec!["Scott"]);
        delete_all(&data).unwrap();
        assert!(load_store(&data).people.is_empty());
        assert_eq!(load_store(&data).on, Some(true));
        let _ = fs::remove_dir_all(&data);
    }

    /// Clips are cut where pk_voice_clips says, and the one to play runs
    /// on to its stretch's end, at most 6 s.
    #[test]
    fn cut_follows_the_stretches() {
        let x: Vec<f32> = (0..30 * RATE).map(|i| i as f32).collect();
        let st = vec![
            Stretch {
                start: 0.0,
                end: 10.0,
                speaker: 1,
            },
            Stretch {
                start: 10.0,
                end: 12.0,
                speaker: 2,
            },
            Stretch {
                start: 12.0,
                end: 17.0,
                speaker: 1,
            },
        ];
        let c = cut(&x, &st);
        let (n, clips, play) = &c.speakers[0];
        assert_eq!(*n, 1);
        assert_eq!(clips.len(), 2);
        assert_eq!(clips[0][0], (RATE / 4) as f32);
        assert_eq!(clips[1][0], (12 * RATE + RATE / 4) as f32);
        assert_eq!(play.len(), PLAY);
        // speaker 2's 2 s: no clean clip, nothing to play
        assert!(c.speakers[1].1.is_empty() && c.speakers[1].2.is_empty());
    }
}
