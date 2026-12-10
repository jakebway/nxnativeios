import SwiftUI
import UniformTypeIdentifiers

struct JitProgram: Hashable { let name: String; let fast: Bool }

struct IPAFile: Identifiable, Hashable {
    let url: URL; let size: Int64; let date: Date
    var id: URL { url }
}

/// The IPA manager: built and downloaded IPAs (Documents/IPAs, also visible in the Files app), with share (to FlareStore), rename and delete.
struct IPAsView: View {
    @State private var files: [IPAFile] = []
    @State private var renaming: IPAFile?
    @State private var newName = ""
    @State private var finishing: IPAFile?
    @Environment(BuildEngine.self) private var engine

    var body: some View {
        NavigationStack {
            List {
                if files.isEmpty {
                    ContentUnavailableView("No IPAs yet", systemImage: "shippingbox", description: Text("Games you build appear here, ready to sign."))
                }
                ForEach(files) { f in
                    VStack(spacing: 10) {
                    HStack(spacing: 14) {
                        Image(systemName: "gamecontroller.fill").font(.title3).foregroundStyle(.white)
                            .frame(width: 48, height: 48)
                            .background(LinearGradient(colors: [.indigo, .purple], startPoint: .topLeading, endPoint: .bottomTrailing), in: RoundedRectangle(cornerRadius: 12, style: .continuous))
                        VStack(alignment: .leading, spacing: 3) {
                            Text(f.url.deletingPathExtension().lastPathComponent).font(.headline).lineLimit(2)
                            Text("\(ByteCountFormatter.string(fromByteCount: f.size, countStyle: .file)) · \(f.date.formatted(date: .abbreviated, time: .shortened))")
                                .font(.caption).foregroundStyle(.secondary)
                        }
                        Spacer(minLength: 4)
                        ShareLink(item: f.url) { Image(systemName: "square.and.arrow.up").font(.body.weight(.semibold)).frame(width: 40, height: 40).background(.tint.opacity(0.15), in: Circle()) }.buttonStyle(.borderless)
                    }
                    ForEach(jitPrograms(for: f), id: \.name) { p in   // a program that makes its code while it runs: recorded on the phone, then made fast here
                        Button { finishing = f } label: {
                            Label(p.fast ? "Add new recordings to \(p.name)" : "Make \(p.name) fast", systemImage: "bolt.fill").frame(maxWidth: .infinity)
                        }
                        .buttonStyle(.borderedProminent).tint(.purple).disabled(engine.running)
                    }
                    if let g = gameFiles(for: f) {   // the game's files, beside its IPA: one tap to the folder, one to copy them to the app's Documents once it is installed
                        HStack(spacing: 10) {
                            Image(systemName: "folder.fill").foregroundStyle(.orange)
                            VStack(alignment: .leading, spacing: 1) {
                                Text("Game files").font(.subheadline.weight(.medium))
                                Text(ByteCountFormatter.string(fromByteCount: g.size, countStyle: .file) + " · move everything in it to the game's folder after installing").font(.caption2).foregroundStyle(.secondary)
                            }
                            Spacer(minLength: 4)
                            Button { openInFiles(g.url) } label: { Label("Open", systemImage: "folder").font(.subheadline) }.buttonStyle(.bordered).controlSize(.small)
                            if let r = g.image { ShareLink(item: r) { Image(systemName: "square.and.arrow.up") }.buttonStyle(.bordered).controlSize(.small) }
                        }
                        .padding(10).background(Color.orange.opacity(0.1), in: RoundedRectangle(cornerRadius: 10, style: .continuous))
                    }
                    }
                    .padding(.vertical, 4)
                    .contextMenu {
                        ShareLink(item: f.url) { Label("Share (open in FlareStore)", systemImage: "square.and.arrow.up") }
                        Button { renaming = f; newName = f.url.deletingPathExtension().lastPathComponent } label: { Label("Rename", systemImage: "pencil") }
                        Button(role: .destructive) { delete(f) } label: { Label("Delete", systemImage: "trash") }
                    }
                    .swipeActions {
                        Button(role: .destructive) { delete(f) } label: { Label("Delete", systemImage: "trash") }
                        Button { renaming = f; newName = f.url.deletingPathExtension().lastPathComponent } label: { Label("Rename", systemImage: "pencil") }.tint(.orange)
                    }
                }
                if !files.isEmpty {
                    Section { } footer: {
                        Text("Total \(ByteCountFormatter.string(fromByteCount: files.reduce(0) { $0 + $1.size }, countStyle: .file)). In FlareStore, keep the Increased Memory Limit entitlement on: the bigger games need it.")
                    }
                }
            }
            .navigationTitle("IPAs")
            .toolbar { Button { openInFiles(Paths.ipas) } label: { Label("Open in Files", systemImage: "folder") } }
            .refreshable { load() }
            .onAppear(perform: load)
            .sheet(item: $finishing) { f in
                NavigationStack {
                    List {
                        Section("Before this step") {
                            Label("Install this IPA with FlareStore and move its game files (the steps after the build).", systemImage: "1.circle.fill")
                            Label("Open the game, pick \(jitPrograms(for: f).first?.name ?? "the game") in its menu and wait for its title screen. It is very slow this first time: the phone records it. Then close the game completely.", systemImage: "2.circle.fill")
                            Label("Do step 2 once more (two recordings are needed).", systemImage: "3.circle.fill")
                        }
                        Section {
                            Button { let ipa = f.url; DocPicker.presentInPlace(folder: true) { u in if let u = u.first { finishing = nil; engine.startFinish(ipa: ipa, recordings: [u]) } } } label: { Label("Choose the recordings folder", systemImage: "folder.fill").frame(maxWidth: .infinity) }
                                .buttonStyle(.borderedProminent)
                            Button { let ipa = f.url; DocPicker.presentInPlace(folder: false) { u in if !u.isEmpty { finishing = nil; engine.startFinish(ipa: ipa, recordings: u) } } } label: { Label("Or choose recording files", systemImage: "doc.on.doc").frame(maxWidth: .infinity) }
                                .buttonStyle(.bordered)
                        } footer: { Text("In the next screen go to On My iPhone → the game, open the folder named “recordings” and tap Open at the bottom. Or choose files: open each run's folder (p1-…) and select all its files. NXnativeiOS then adds the recorded code to this IPA; install it again with FlareStore (your saves stay).") }
                    }
                    .navigationTitle("Make it fast").navigationBarTitleDisplayMode(.inline)
                    .toolbar { Button("Cancel") { finishing = nil } }
                }
            }
            .alert("Rename", isPresented: Binding(get: { renaming != nil }, set: { if !$0 { renaming = nil } })) {
                TextField("Name", text: $newName)
                Button("Rename") { rename() }
                Button("Cancel", role: .cancel) { renaming = nil }
            }
        }
    }

    private func load() {
        Paths.ensure()
        let keys: [URLResourceKey] = [.fileSizeKey, .contentModificationDateKey]
        let urls = (try? FileManager.default.contentsOfDirectory(at: Paths.ipas, includingPropertiesForKeys: keys)) ?? []
        files = urls.filter { $0.pathExtension.lowercased() == "ipa" }.map { u in
            let v = try? u.resourceValues(forKeys: Set(keys))
            return IPAFile(url: u, size: Int64(v?.fileSize ?? 0), date: v?.contentModificationDate ?? .distantPast)
        }.sorted { $0.date > $1.date }
    }
    /// The programs of this IPA that need their recordings made into an image ("<name>.jit.json", written by the build)
    private func jitPrograms(for f: IPAFile) -> [JitProgram] {
        let u = f.url.deletingPathExtension().appendingPathExtension("jit.json")
        guard let d = try? Data(contentsOf: u), let j = try? JSONSerialization.jsonObject(with: d) as? [String: Any], let ps = j["programs"] as? [[String: Any]] else { return [] }
        return ps.compactMap { p in (p["name"] as? String).map { JitProgram(name: $0, fast: (p["fast"] as? Bool) ?? false) } }
    }
    /// "<name> game files" beside the IPA (romfs.img and the msl folder), when the build left them out of the IPA
    private func gameFiles(for f: IPAFile) -> (url: URL, size: Int64, image: URL?)? {
        let dir = f.url.deletingPathExtension().path + " game files"
        let u = URL(fileURLWithPath: dir, isDirectory: true)
        guard FileManager.default.fileExists(atPath: u.path) else { return nil }
        let img = u.appendingPathComponent("romfs.img")
        return (u, Storage.size(u), FileManager.default.fileExists(atPath: img.path) ? img : nil)
    }
    private func delete(_ f: IPAFile) {
        try? FileManager.default.removeItem(at: f.url)
        try? FileManager.default.removeItem(at: URL(fileURLWithPath: f.url.deletingPathExtension().path + " game files"))   // nothing left behind
        try? FileManager.default.removeItem(at: f.url.deletingPathExtension().appendingPathExtension("jit.json"))
        load()
    }
    private func rename() {
        guard let f = renaming else { return }
        let clean = newName.trimmingCharacters(in: .whitespaces).replacingOccurrences(of: "/", with: "-")
        if !clean.isEmpty {
            let dir = f.url.deletingLastPathComponent(), old = f.url.deletingPathExtension().lastPathComponent
            try? FileManager.default.moveItem(at: f.url, to: dir.appendingPathComponent(clean + ".ipa"))
            try? FileManager.default.moveItem(at: dir.appendingPathComponent(old + " game files"), to: dir.appendingPathComponent(clean + " game files"))   // its files and notes keep up with it
            try? FileManager.default.moveItem(at: dir.appendingPathComponent(old + ".jit.json"), to: dir.appendingPathComponent(clean + ".jit.json"))
        }
        renaming = nil; load()
    }
}

/// The Files app, opened on a folder of this app's Documents (the folder is created first: Files only lists what exists).
@MainActor func openInFiles(_ dir: URL) {
    try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    if let u = URL(string: "shareddocuments://" + dir.path.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed)!) { UIApplication.shared.open(u) }
}
