import SwiftUI
import UIKit

// Speakers recognized in other recordings, on the screen (PKT-48; Voices is
// their state), as the desktop's window has them (ui/app.js, openCard,
// renderVoices, voicesShown): a mark after a recognized name, a line that
// says once what it means, a speaker's card, and Saved speakers.

/// The mark of a recognized name (app.js, ICON.spark): a four-pointed star,
/// as an image the size of side, to stand in a line of text after the name
/// and take the text's color.
@MainActor func sparkImage(_ side: CGFloat) -> UIImage {
    let size = CGSize(width: side, height: side)
    let image = UIGraphicsImageRenderer(size: size).image { _ in
        let k = side / 24
        let at = { (x: CGFloat, y: CGFloat) in CGPoint(x: x * k, y: y * k) }
        let p = UIBezierPath()
        p.move(to: at(12, 2))
        for (x, y) in [
            (14.6, 9.4), (22, 12), (14.6, 14.6), (12, 22), (9.4, 14.6), (2, 12), (9.4, 9.4),
        ] {
            p.addLine(to: at(x, y))
        }
        p.close()
        UIColor.black.setFill()
        p.fill()
    }
    return image.withRenderingMode(.alwaysTemplate)
}

/// The mark's size beside text of em: the desktop's 11 px at its 15.
let sparkSize: CGFloat = 0.73

/// The mark beside a name that is not a line of text (the names over the
/// transcript, the line that explains it): 55% of the ink, as the
/// desktop's.
struct Spark: View {
    var text: CGFloat = 13
    @Environment(\.dynamicTypeSize) private var type

    var body: some View {
        let side = (sparkSize * PkType.ui.scaled(type, text)).rounded()
        PkIcon.spark
            .frame(width: side, height: side)
            .foregroundStyle(Pk.ink.opacity(0.55))
    }
}

/// Under the strip, the first time a transcript has a recognized name: what
/// the mark means and where the people are, until Got it, once
/// (Voices.seen; app.js, voicesShown).
struct RecognizedLine: View {
    var body: some View {
        let words = HStack(alignment: .firstTextBaseline, spacing: 6) {
            Spark().alignmentGuide(.firstTextBaseline) { $0.height }
            Text(L("voices_recd_line"))
                .pk(PkType.small)
                .foregroundStyle(Pk.inkMuted)
                .fixedSize(horizontal: false, vertical: true)
        }
        let buttons = HStack(spacing: 4) {
            LinkButton(text: L("voices_open")) { Voices.shared.showing = true }
            LinkButton(text: L("voices_got_it")) { Voices.shared.gotIt() }
        }
        ViewThatFits(in: .horizontal) {
            HStack(alignment: .firstTextBaseline, spacing: 12) {
                words.fixedSize()
                buttons
                Spacer(minLength: 0)
            }
            VStack(alignment: .leading, spacing: 0) {
                words
                buttons.padding(.leading, -4)
            }
        }
    }
}

/// A name's field in a sheet: sunk, 44 tall, the name selected when it
/// opens, so that typing replaces it (the desktop's field.select()). The
/// selection is the UIKit field's own, made a turn after it begins
/// editing: TextField's selection binding set with the focus leaves the
/// caret at the end on a phone (iPhone 16e, iOS 26: typing added to
/// "Speaker 1").
private struct NameField: View {
    @Binding var name: String
    let submit: () -> Void
    @FocusState private var typing: Bool

    var body: some View {
        TextField(L("speakers_name"), text: $name)
            .font(PkType.ui.font(15))
            .foregroundStyle(Pk.ink)
            .textInputAutocapitalization(.words)
            .autocorrectionDisabled()
            .submitLabel(.done)
            .focused($typing)
            .onSubmit(submit)
            .padding(.horizontal, 12)
            .frame(minHeight: 44)
            .background(Pk.sunk, in: RoundedRectangle(cornerRadius: Radius.radiusUi))
            .accessibilityLabel(L("speakers_name"))
            .onReceive(
                NotificationCenter.default.publisher(
                    for: UITextField.textDidBeginEditingNotification)
            ) { began in
                guard let field = began.object as? UITextField else { return }
                DispatchQueue.main.async {
                    field.selectedTextRange = field.textRange(
                        from: field.beginningOfDocument, to: field.endOfDocument)
                }
            }
            .task {
                // once the sheet is up: a field focused as it rises loses the keyboard
                try? await Task.sleep(for: .milliseconds(350))
                typing = true
            }
    }
}

/// A clip's button: Play, or Pause while it is the one playing.
private struct ClipButton: View {
    let key: String
    let name: String
    var enabled = true
    let url: @Sendable () throws -> URL

    var body: some View {
        let on = Clips.shared.playing == key
        IconButton(
            icon: on ? .pause : .play, label: L(on ? "voices_pause" : "voices_play", name),
            kind: .ghost
        ) {
            let url = url
            Clips.shared.toggle(key) { try url() }
        }
        .disabled(!enabled)
    }
}

/// A speaker's card (app.js, openCard), from Rename in the Speakers menu
/// and in Who's speaking: whose it is, Play where their clip was kept, to
/// hear who is being named, and their name's field; under it what the name
/// typed does where that is more than a name (it joins another speaker, or
/// the field is empty), and who it could be, only while typing: the
/// transcript's other named speakers, then the saved people. iOS's alert had
/// the field alone, and could not select the name in it.
struct SpeakerCard: View {
    let n: Int
    @State private var name = ""
    @State private var tall: CGFloat = 220
    @Environment(\.horizontalSizeClass) private var size
    #if DEBUG
        /// what the field holds when the card opens, for the simulator's
        /// screenshots (Root, -typed)
        @MainActor static var typed: String?
    #endif

    private struct Offered: Identifiable {
        let name: String
        /// the speaker of this transcript whose name it is, if one's
        let here: Int?
        var id: String { name.lowercased() }
    }

    var body: some View {
        let t = Transcriber.shared
        let v = Voices.shared
        let shown = Speakers.nameOf(t.names, n)
        let typed = name.trimmingCharacters(in: .whitespaces)
        let other = typed.isEmpty ? nil : Speakers.joinee(t.segments, t.names, n, typed)
        let says =
            other.map { L("speakers_joins", Speakers.nameOf(t.names, $0)) }
            ?? (typed.isEmpty && !Speakers.given(t.names, n).isEmpty
                ? L("speakers_unnames", L("speakers_default", n)) : nil)
        let offered = typed == shown ? [] : like(typed)
        let id = t.id
        VStack(alignment: .leading, spacing: 0) {
            HStack(alignment: .firstTextBaseline, spacing: 8) {
                SpeakerMark(n: n, text: 15)
                    .alignmentGuide(.firstTextBaseline) { $0.height }
                Text(L("speakers_card_title"))
                    .pk(PkType.ui)
                    .foregroundStyle(Pk.ink)
                    .accessibilityAddTraits(.isHeader)
            }
            HStack(spacing: 8) {
                if v.heard.contains(n) {
                    ClipButton(key: "heard \(n)", name: shown) { try Core.heardWav(id, n) }
                }
                NameField(name: $name) { done(typed) }
            }
            .padding(.top, 12)
            if let says {
                Text(says)
                    .pk(PkType.small)
                    .foregroundStyle(Pk.inkMuted)
                    .padding(.top, 8)
            }
            if !offered.isEmpty {
                VStack(spacing: 0) {
                    ForEach(offered) { o in
                        Button {
                            done(o.name)
                        } label: {
                            HStack(alignment: .firstTextBaseline, spacing: 8) {
                                if let here = o.here {
                                    // "in this transcript" beside the name
                                    // where both fit, and under it where
                                    // they do not (large text, a long
                                    // language): neither is cut for the other
                                    ViewThatFits(in: .horizontal) {
                                        HStack(alignment: .firstTextBaseline, spacing: 8) {
                                            MarkedName(n: here, name: o.name, text: 15)
                                            Text(L("speakers_same_here"))
                                                .pk(PkType.small)
                                                .foregroundStyle(Pk.inkMuted)
                                                .lineLimit(1)
                                        }
                                        VStack(alignment: .leading, spacing: 2) {
                                            MarkedName(n: here, name: o.name, text: 15)
                                            Text(L("speakers_same_here"))
                                                .pk(PkType.small)
                                                .foregroundStyle(Pk.inkMuted)
                                                .fixedSize(horizontal: false, vertical: true)
                                        }
                                        .padding(.vertical, 8)
                                    }
                                } else {
                                    Text(o.name)
                                        .font(PkType.ui.font(15))
                                        .foregroundStyle(Pk.ink)
                                        .lineLimit(1)
                                }
                                Spacer(minLength: 0)
                            }
                            .frame(minHeight: 44)
                            .contentShape(Rectangle())
                        }
                        .buttonStyle(.plain)
                    }
                }
                .padding(.top, 4)
            }
            HStack(spacing: 8) {
                Spacer(minLength: 0)
                PkButton(text: L("ask_cancel"), kind: .ghost, minWidth: 80) {
                    AppState.shared.renaming = nil
                }
                PkButton(text: L("speakers_rename_do"), kind: .primary, minWidth: 80) {
                    done(typed)
                }
            }
            .padding(.top, 16)
        }
        .padding(.horizontal, sheetEdge(size))
        .padding(.top, 24)
        .padding(.bottom, 20)
        .onGeometryChange(for: CGFloat.self) {
            $0.size.height
        } action: {
            tall = $0
        }
        .frame(maxHeight: .infinity, alignment: .top)
        .presentationDetents([.height(tall)])
        .background(Pk.ground)
        .onAppear {
            name = shown
            #if DEBUG
                if let typed = SpeakerCard.typed { name = typed }
            #endif
            v.refresh()
        }
        .onDisappear { Clips.shared.stop() }
    }

    /// Who the name typed could be: the transcript's other named speakers,
    /// then the saved people, each name once (Voices.like).
    private func like(_ typed: String) -> [Offered] {
        let t = Transcriber.shared
        let v = Voices.shared
        var all: [Offered] = Speakers.present(t.segments)
            .filter { $0 != n && !Speakers.given(t.names, $0).isEmpty }
            .map { Offered(name: Speakers.given(t.names, $0), here: $0) }
        if v.offered && v.on {
            for p in v.people where !all.contains(where: { $0.id == p.name.lowercased() }) {
                all.append(Offered(name: p.name, here: nil))
            }
        }
        var seen: Set<String> = []
        all = all.filter { seen.insert($0.id).inserted }
        return Voices.like(typed, all.map(\.name)).compactMap { k in
            all.first { $0.name == k }
        }
    }

    private func done(_ v: String) {
        let s = AppState.shared
        s.renaming = nil
        s.renameSpeaker(n, v)
    }
}

/// Saved speakers (app.js, renderVoices): what it is for; the people by
/// name, each with Play, the transcripts they speak in, and a menu (Rename,
/// Voices, Forget); a search once they are more than a glance; at the foot,
/// under the list, whether speakers are recognized at all, and Forget all.
/// A person's Voices are the ways they were heard, each with the recording
/// it came from and Remove. Rename to another person's name makes the two
/// one, which the question says first. A sheet, as Manage models is.
struct SavedSpeakers: View {
    @State private var query = ""
    /// whose voices are shown, by id; nil for the people
    @State private var of: String?
    @State private var renaming: Voices.Person?
    @State private var renamed = ""
    @State private var forgetting: Voices.Person?
    @State private var forgettingAll = false
    /// Half the screen, or all of it where half leaves the people under two
    /// rows of room below the words over them: by measure (room, listTop),
    /// once. On an iPhone SE at the largest text the half sheet showed part
    /// of one row between its words and its foot (the fit check, 2026-12-05).
    @State private var detent: PresentationDetent = .medium
    @State private var room: CGFloat = 0
    @State private var listTop: CGFloat = 0
    @State private var grew = false
    @ScaledMetric(relativeTo: .body) private var twoRows: CGFloat = 112
    @Environment(\.horizontalSizeClass) private var size

    private func fit() {
        guard !grew, detent == .medium, room > 0, listTop > 0, room - listTop < twoRows else {
            return
        }
        grew = true
        detent = .large
    }

    var body: some View {
        let v = Voices.shared
        let person = of.flatMap { id in v.people.first { $0.id == id } }
        VStack(spacing: 0) {
            ScrollView {
                VStack(alignment: .leading, spacing: 0) {
                    if let person {
                        voices(person)
                    } else {
                        people(v)
                    }
                }
                .padding(.horizontal, sheetEdge(size))
                .padding(.top, 24)
                .padding(.bottom, 12)
                .coordinateSpace(name: "saved")
            }
            .scrollBounceBehavior(.basedOnSize)
            .onGeometryChange(for: CGFloat.self) {
                $0.size.height
            } action: {
                room = $0
                fit()
            }
            Line()
            foot(v, people: person == nil)
                .padding(.horizontal, sheetEdge(size))
                .padding(.top, 8)
                .padding(.bottom, 12)
        }
        .presentationDetents([.medium, .large], selection: $detent)
        .background(Pk.ground)
        .onAppear { v.refresh() }
        .onDisappear { Clips.shared.stop() }
        .alert(
            L("voices_rename"),
            isPresented: Binding(get: { renaming != nil }, set: { if !$0 { renaming = nil } }),
            presenting: renaming
        ) { p in
            TextField(L("speakers_name"), text: $renamed)
                .textInputAutocapitalization(.words)
                .autocorrectionDisabled()
            Button(L("ask_cancel"), role: .cancel) { renaming = nil }
            Button(L("speakers_rename_do")) {
                v.rename(p, renamed)
                renaming = nil
            }
        } message: { p in
            if let o = v.other(renamed, than: p) { Text(L("voices_merges", o.name)) }
        }
        .alert(
            L("voices_delete_title", forgetting?.name ?? ""),
            isPresented: Binding(get: { forgetting != nil }, set: { if !$0 { forgetting = nil } }),
            presenting: forgetting
        ) { p in
            Button(L("voices_forget"), role: .destructive) {
                v.forget(p)
                forgetting = nil
            }
            Button(L("ask_cancel"), role: .cancel) { forgetting = nil }
        } message: { _ in
            Text(L("voices_delete_text"))
        }
        .alert(L("voices_delete_all_title"), isPresented: $forgettingAll) {
            Button(L("voices_delete_all"), role: .destructive) { v.forgetAll() }
            Button(L("ask_cancel"), role: .cancel) {}
        } message: {
            Text(L("voices_delete_all_text"))
        }
    }

    @ViewBuilder private func people(_ v: Voices) -> some View {
        let q = query.trimmingCharacters(in: .whitespaces).lowercased()
        let shown = q.isEmpty ? v.people : v.people.filter { $0.name.lowercased().contains(q) }
        Text(L("voices_title"))
            .pk(PkType.ui)
            .foregroundStyle(Pk.ink)
            .accessibilityAddTraits(.isHeader)
        Text(L(v.people.isEmpty ? "voices_none" : "voices_intro"))
            .pk(PkType.small)
            .foregroundStyle(Pk.inkMuted)
            .fixedSize(horizontal: false, vertical: true)
            .padding(.top, 4)
        if v.people.count > 6 {
            HStack(spacing: 8) {
                PkIcon.search.frame(width: 16, height: 16).foregroundStyle(Pk.inkMuted)
                TextField(L("voices_search"), text: $query)
                    .font(PkType.ui.font(15))
                    .foregroundStyle(Pk.ink)
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                    .submitLabel(.search)
            }
            .padding(.horizontal, 12)
            .frame(minHeight: 44)
            .background(Pk.sunk, in: RoundedRectangle(cornerRadius: Radius.radiusUi))
            .padding(.top, 12)
        }
        if !shown.isEmpty {
            VStack(spacing: 0) {
                ForEach(shown) { p in
                    Line()
                    HStack(spacing: 8) {
                        clip(p.voices.first, p.name)
                        VStack(alignment: .leading, spacing: 0) {
                            Text(p.name).pk(PkType.ui).foregroundStyle(Pk.ink).lineLimit(1)
                            if p.transcripts > 0 {
                                Text(L("voices_in", count: p.transcripts))
                                    .pk(PkType.small)
                                    .foregroundStyle(Pk.inkMuted)
                            }
                        }
                        Spacer(minLength: 0)
                        Menu {
                            Button(L("voices_rename")) {
                                renamed = p.name
                                renaming = p
                            }
                            Button(L("voices_voices")) {
                                Clips.shared.stop()
                                of = p.id
                            }
                            Button(L("voices_forget"), role: .destructive) { forgetting = p }
                        } label: {
                            PkIcon.dots.frame(width: 18, height: 18)
                                .foregroundStyle(Pk.ink)
                                .frame(width: 44, height: 44)
                                .contentShape(Rectangle())
                        }
                        .accessibilityLabel(L("voices_more", p.name))
                    }
                    .padding(.vertical, 6)
                }
                Line()
            }
            .padding(.top, 12)
            .onGeometryChange(for: CGFloat.self) {
                $0.frame(in: .named("saved")).minY
            } action: {
                listTop = $0
                fit()
            }
        }
    }

    /// One person's voices.
    @ViewBuilder private func voices(_ p: Voices.Person) -> some View {
        Button {
            Clips.shared.stop()
            of = nil
        } label: {
            HStack(spacing: 6) {
                PkIcon.back.frame(width: 16, height: 16)
                Text(L("voices_back")).font(PkType.ui.font(14))
            }
            .foregroundStyle(Pk.ink)
            .frame(minHeight: 44)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .padding(.top, -12)
        Text(p.name)
            .pk(PkType.ui)
            .foregroundStyle(Pk.ink)
            .accessibilityAddTraits(.isHeader)
        Text(L("voices_of_about", p.name))
            .pk(PkType.small)
            .foregroundStyle(Pk.inkMuted)
            .fixedSize(horizontal: false, vertical: true)
            .padding(.top, 4)
        VStack(spacing: 0) {
            ForEach(p.voices) { s in
                Line()
                // Remove beside where the voice is from, on one line; and
                // under it, at the end, where the two do not fit: the words
                // whole, a file's name cut in its middle only past two
                // lines of the sheet's width
                let from = Text(
                    s.file.isEmpty ? L("voices_from_gone") : L("voices_from", s.file)
                )
                .pk(PkType.ui)
                .foregroundStyle(Pk.ink)
                let remove = PkButton(text: L("voices_remove"), minWidth: 80) {
                    Voices.shared.remove(s, of: p)
                }
                .disabled(p.voices.count < 2)
                ViewThatFits(in: .horizontal) {
                    HStack(spacing: 8) {
                        clip(s, p.name)
                        from.lineLimit(1)
                        Spacer(minLength: 0)
                        remove
                    }
                    VStack(alignment: .trailing, spacing: 4) {
                        HStack(spacing: 8) {
                            clip(s, p.name)
                            from
                                .lineLimit(s.file.isEmpty ? nil : 2)
                                .truncationMode(.middle)
                                .fixedSize(horizontal: false, vertical: true)
                            Spacer(minLength: 0)
                        }
                        remove
                    }
                }
                .padding(.vertical, 6)
            }
            Line()
        }
        .padding(.top, 12)
    }

    private func clip(_ s: Voices.Voice?, _ name: String) -> some View {
        let id = s?.id ?? ""
        return ClipButton(key: "voice " + id, name: name, enabled: s?.audio == true) {
            try Core.voiceWav(id)
        }
    }

    /// Under the list: whether speakers are recognized, Forget all, Close.
    @ViewBuilder private func foot(_ v: Voices, people: Bool) -> some View {
        VStack(spacing: 4) {
            if people {
                Toggle(isOn: Binding(get: { v.on }, set: { v.set($0) })) {
                    Text(L("voices_toggle"))
                        .pk(PkType.ui)
                        .foregroundStyle(Pk.ink)
                        .fixedSize(horizontal: false, vertical: true)
                }
                .tint(Pk.plume)
                .frame(minHeight: 44)
            }
            HStack(spacing: 8) {
                if people && !v.people.isEmpty {
                    PkButton(text: L("voices_delete_all"), kind: .delete, minWidth: 80) {
                        forgettingAll = true
                    }
                }
                Spacer(minLength: 0)
                PkButton(text: L("sheet_close"), minWidth: 80) { v.showing = false }
            }
        }
    }
}

private struct Line: View {
    var body: some View {
        Rectangle().fill(Pk.sunk).frame(height: 1)
    }
}
