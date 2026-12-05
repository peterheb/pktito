package net.pktito.app

import org.json.JSONObject

/**
 * The engine and the desktop app's Rust core, in libpktito_app.so (native.sh builds it;
 * src-tauri/src/android.rs is this object's other half). A transcript crosses as JSON: its
 * duration, whether it is complete, the model that made it, and its segments, each a sentence with
 * its words and their times; the catalog, a download's state and the recent list cross as JSON too.
 * What fails comes back as an IOException that says why.
 */
object Engine {
    init {
        System.loadLibrary("pktito_app")
    }

    /** Told what the transcription has got to, on its thread. */
    interface Progress {
        /**
         * The audio is read: its length in seconds, a video's frame rate (0 for audio), and its
         * loudness in slices, 0 to 255 each.
         */
        fun audio(duration: Double, fps: Double, peaks: ByteArray)

        /**
         * While Android's decoder reads it: how far it has got, a fraction, a whole percent at a
         * time. A WAV or FLAC, read in a moment by pktito's readers, tells nothing.
         */
        fun reading(fraction: Double)

        /** After each chunk: the fraction of the audio done, and the segments just done. */
        fun update(done: Double, segments: String)
    }

    /** Told how far findSpeakers has got, on its thread. */
    interface Heard {
        /**
         * The fraction of the recording the diarizer has heard, a whole percent at a time, and the
         * speaker bar so far as JSON: the stretches ended since the last ("closed") and those going
         * where it has got to ("open"), each as the transcript's stretches are; and "again" where
         * the bar started over, "closed" then all of it.
         */
        fun done(fraction: Double, bar: String)
    }

    /** Told how a model's download stands, on its thread. */
    interface Download {
        /**
         * download.rs's State, as JSON: the model, its step, the bytes got of its total, the speed,
         * the server, what went wrong.
         */
        fun state(json: String)
    }

    /**
     * Where a transcript's recording, as pktito heard it, is kept to be read again (audiocache.rs):
     * dir, the cache's folder (Recents.kept); id, the transcript's; what, size and modified, the
     * recording as the recent list knows it, so that a changed one is read afresh. A size of 0, not
     * known, keeps nothing.
     */
    class Kept(
        @JvmField val dir: String,
        @JvmField val id: String,
        @JvmField val what: String,
        @JvmField val size: Long,
        @JvmField val modified: Long,
    )

    /** The model at path and a transcriber for it: a handle for the calls below. */
    @JvmStatic external fun load(path: String): Long

    @JvmStatic external fun free(handle: Long)

    /**
     * The phone's NPU as Qualcomm's QNN describes it, as a graph compiled for it names it
     * (model.rs, Graph's chip: "57,75,8,1,0"), where this build has QNN and its libraries for the
     * chip are in libs, the app's native library folder; else an IOException that says why. 137 to
     * 168 ms on the Googlebook: off the main thread, once (Editions).
     */
    @JvmStatic external fun npuChip(libs: String): String

    /**
     * handle's encoder on the phone's NPU: the graph at graph, compiled on a PC for this chip, read
     * in a second or less; the seconds it took. Where QNN refuses it, an IOException with why, and
     * handle's encoder stays the model's own, which a slim file has not.
     */
    @JvmStatic external fun npu(handle: Long, graph: String, libs: String): Double

    /** The model, the backend and the threads it runs on. */
    @JvmStatic external fun about(handle: Long): String

    /**
     * The engine's code for this processor, by its name and what it uses: "neon-dp (ARMv8.2 NEON:
     * SDOT int8, fp32)".
     */
    @JvmStatic external fun backend(): String

    /**
     * The credit of each model the app can use, from the catalog, for About's Models, as JSON:
     * [{name, task, by, license, license_url, source, and changes and notice where it has them}].
     */
    @JvmStatic external fun credits(): String

    /**
     * The recording open at fd, read and transcribed on this thread: the transcript. fd stays the
     * caller's; name is what an error calls it. One that can't be read throws its problem
     * (problem). With diar (loadDiarizer's, or 0 for none), each segment one speaker's and saying
     * whose, the diarizer heard in the same pass, and the speakers' stretches with them.
     */
    @JvmStatic
    external fun transcribe(
        handle: Long,
        diar: Long,
        fd: Int,
        name: String,
        kept: Kept?,
        progress: Progress,
    ): String

    /**
     * The catalog's key (strings.rs, Problem; words) for a recording transcribe could not read,
     * which it throws as JSON with what said so; that goes to the log alone, as on iOS (the layout
     * audit, 2026-11-01). Null for any other failure.
     */
    fun problem(e: Throwable): String? = runCatching {
        JSONObject(e.message ?: "").getString("key")
    }
        .getOrNull()

    /** A new transcription is on its way: no stop or quiet before this is for it. */
    @JvmStatic external fun begin()

    /**
     * The transcription running stops where it is: before it reads the recording, within a percent
     * of reading it, or before its next chunk.
     */
    @JvmStatic external fun stop()

    /** The transcription running goes on without its speakers from its next chunk. */
    @JvmStatic external fun quiet()

    /**
     * A transcript as a file of the kind ext names: txt, md, srt, vtt or json, the desktop's bytes;
     * times puts each sentence's time before it in txt and md, and speakers each turn's name, where
     * the switch shows them (Speakers.shown).
     */
    @JvmStatic
    external fun format(
        transcript: String,
        ext: String,
        name: String,
        times: Boolean,
        speakers: Boolean,
    ): String

    /**
     * The diarizer the app offers, as JSON: its name, licence, file and bytes, what a download that
     * stopped kept of it, and whether it is in dir, the models folder; "" where this build has
     * none.
     */
    @JvmStatic external fun diarizer(dir: String): String

    /**
     * The diarizer's model at path and a diarizer for it, on the threads its race kept before on
     * device (Editions.device): a handle for transcribe and findSpeakers. freeDiarizer keeps what a
     * race kept.
     */
    @JvmStatic external fun loadDiarizer(path: String, device: String): Long

    @JvmStatic external fun freeDiarizer(handle: Long)

    /**
     * The speaker model's files in dir, the models folder, deleted for Manage models: the model and
     * what a download of it kept, or with part what the download kept alone. Nothing may have it
     * loaded (Speakers.delete). An IOException with why it couldn't.
     */
    @JvmStatic external fun deleteDiarizer(dir: String, part: Boolean)

    /**
     * Who said what in a finished transcript, from its recording open at fd, without transcribing
     * it again: the transcript with each segment one speaker's, the speakers' stretches, and no
     * names; heard told how far it has got, and the bar as it fills. One that can't be read throws
     * its problem, as transcribe does.
     */
    @JvmStatic
    external fun findSpeakers(
        diar: Long,
        fd: Int,
        name: String,
        transcript: String,
        kept: Kept?,
        heard: Heard,
    ): String

    /**
     * A kept transcript's speakers as transcript has them now, found or changed on the screen: its
     * segments, names and stretches in place of the ones it was kept with.
     */
    /**
     * The kept recordings in dir (Kept) of every transcript but keep's, a JSON list of the recent
     * list's ids, newest first, let go, and the oldest past the cache's cap.
     */
    @JvmStatic external fun pruneKept(dir: String, keep: String)

    /** Transcript to takes transcript from's kept recording, where it has none (audiocache.rs). */
    @JvmStatic external fun adoptKept(dir: String, from: String, to: String)

    @JvmStatic external fun keepSpeakers(data: String, id: String, transcript: String)

    /**
     * The recent list in data, the app's files (Recents.data), newest first, as JSON: each
     * transcript's id, the URI it was read from (path), its name, length (duration), when it
     * finished in seconds since 1970, what it took, the model, a video's frame rate, and the file's
     * size and last change as it was transcribed (size, modified; 0 where not known), the desktop's
     * recent.rs.
     */
    @JvmStatic external fun recent(data: String): String

    /**
     * A finished transcript at the top of the list, in place of an earlier one of the same file:
     * item, the list's fields, as JSON; transcript, what transcribe gave; peaks, its loudness. The
     * list after.
     */
    @JvmStatic
    external fun keep(data: String, item: String, transcript: String, peaks: ByteArray): String

    /**
     * A transcript of the list as it is kept: the list's fields, its peaks and its segments, as
     * JSON.
     */
    @JvmStatic external fun openRecent(data: String, id: String): String

    /** One transcript off the list; the file it was made from stays. The list after. */
    @JvmStatic external fun forget(data: String, id: String): String

    /** The list emptied. */
    @JvmStatic external fun clearRecent(data: String)

    /**
     * A transcript's file found again at path, a URI, with its size and last change (0 where not
     * known), in place of the ones it was kept with. The list after.
     */
    @JvmStatic
    external fun relink(data: String, id: String, path: String, size: Long, modified: Long): String

    /**
     * The frames or pages of the recording open at fd, for views of it from a time on
     * (src-tauri/src/view.rs), which Android's player starts afresh at, where it seeks an MP3 or an
     * Ogg file seconds from where it says: a handle for view, or 0 for a recording of another kind,
     * which the player is handed as it is. fd stays the caller's. Read off the main thread: each of
     * an MP3's frames is read.
     */
    @JvmStatic external fun viewIndex(fd: Int): Long

    @JvmStatic external fun viewIndexFree(index: Long)

    /**
     * The recording from t seconds in, as a player's data source (ViewSource): a handle, or 0 where
     * it cannot be cut.
     */
    @JvmStatic external fun view(index: Long, t: Double): Long

    /**
     * Where a view's first sample is in the recording, in seconds: the player's time in it counts
     * from there.
     */
    @JvmStatic external fun viewStart(view: Long): Double

    /** A view's bytes. */
    @JvmStatic external fun viewSize(view: Long): Long

    /**
     * Up to n of a view's bytes from pos, into buf from off: how many, or -1 at its end or a read
     * that failed.
     */
    @JvmStatic external fun viewRead(view: Long, pos: Long, buf: ByteArray, off: Int, n: Int): Int

    @JvmStatic external fun viewFree(view: Long)

    /**
     * The models models.pktito.net serves, as JSON, each as the core sees it in dir, the app's
     * models folder, for device (Editions.device): the edition chosen, what runs, why the NPU
     * refused, what Manage models offers (editions.rs, View; docs/EDITIONS.md).
     */
    @JvmStatic external fun catalog(dir: String, device: String): String

    /**
     * The files in dir from before 0.9.6 given their records, and swaps cut short finished: once a
     * launch, off the main thread.
     */
    @JvmStatic external fun adopt(dir: String)

    /** Whether name has a download that checked and waits to be put in place (settle). */
    @JvmStatic external fun pending(dir: String, name: String): Boolean

    /**
     * name's downloads that checked put in place over the files they replace; an IOException with
     * why. Only while no engine holds name's files.
     */
    @JvmStatic external fun settle(dir: String, name: String)

    /**
     * The NPU refused name's edition for why, on device: its graph deleted, and where it was the
     * catalog's the refusal recorded, until the system, the app or the graph changes (true).
     */
    @JvmStatic
    external fun refuse(
        dir: String,
        name: String,
        edition: String,
        device: String,
        why: String,
    ): Boolean

    /**
     * A transcription finished on name's edition with the model file at model: once an NPU's
     * edition has run from its own slim file, the whole .pkf goes. Whether it went.
     */
    @JvmStatic external fun ran(dir: String, name: String, edition: String, model: String): Boolean

    /** Every file of name's in dir, their records and parts, and its refusals. */
    @JvmStatic external fun delete(dir: String, name: String)

    /**
     * Files of the catalog model name downloaded into dir in turn (files, a JSON array of the
     * catalog's names for them: an edition, or a graph alone), or their download gone on with from
     * what it kept, on this thread, each checked against its size and SHA-256, and tried again by
     * itself while the network is away (the desktop's download.rs): progress hears each change, the
     * files' bytes counted as one. The last file's path, or "" where it stopped short, paused,
     * cancelled or failed, as the last state says.
     */
    @JvmStatic
    external fun download(dir: String, name: String, files: String, progress: Download): String

    /** The download running stops before its next read, keeping what it has. */
    @JvmStatic external fun pauseDownload()

    /** The download running, waiting to try again after the network failed it, tries now. */
    @JvmStatic external fun retryDownload()

    /**
     * The download of files of name (as download takes them) stops and what it had is deleted, its
     * files done too: by its own thread, which says so, if it runs (true), else here (false).
     */
    @JvmStatic external fun cancelDownload(dir: String, name: String, files: String): Boolean

    /**
     * What a model file that load refused for why means, as the desktop's key for its words
     * ("model_file.not_model").
     */
    @JvmStatic external fun trouble(why: String): String
}
