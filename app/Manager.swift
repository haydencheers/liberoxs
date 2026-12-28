// SPDX-License-Identifier: GPL-3.0-or-later
//
// Liberoxs Manager: the Windows there are on this Mac (environments, tools/liberoxs --env), their programs, and what
// one does with them, to click on. All of it is done by tools/liberoxs; what is started goes on when this app is quit.
//
// For tests, LIBEROXS_MANAGER_SCRIPT: commands separated by ';':
//   select NAME | open PROGRAM | desktop | stop | stopnow | update | new NAME [cpus=N memory=GB disk=GB] | copy NAME [the same] | remove | search TEXT | sheet new|copy|remove|run|settings | set cpus=N memory=GB disk=GB
//   click X Y | wait SECONDS | until STATE | snapshot FILE.png | print | quit
// It does nothing to any environment unless LIBEROXS_HOME names a folder of the test's own.
import AppKit
import SwiftUI

// MARK: tools/liberoxs

enum Tool {
    static let path = Bundle.main.object(forInfoDictionaryKey: "LiberoxsStarter") as? String ?? ""
    static let script = ProcessInfo.processInfo.environment["LIBEROXS_MANAGER_SCRIPT"]

    /// Runs it in a session of its own, so that it outlives this app; what it prints goes to a file, and each whole line to `said`.
    static func run(_ args: [String], said: (@MainActor (String) -> Void)? = nil) async -> (code: Int32, text: String) {
        let file = FileManager.default.temporaryDirectory.appending(path: "liberoxs-manager-\(UUID().uuidString).txt")
        defer { try? FileManager.default.removeItem(at: file) }
        var environment = ProcessInfo.processInfo.environment.filter { !$0.key.hasPrefix("LIBEROXS_MANAGER") }
        environment["LIBEROXS_DOCK"] = "1"      // answers with codes 75 and 76 (host/kterm.h)
        var files: posix_spawn_file_actions_t?
        var how: posix_spawnattr_t?
        posix_spawn_file_actions_init(&files)
        posix_spawnattr_init(&how)
        defer { posix_spawn_file_actions_destroy(&files); posix_spawnattr_destroy(&how) }
        posix_spawnattr_setflags(&how, Int16(POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSID))
        posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0)
        posix_spawn_file_actions_addopen(&files, 1, file.path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0o600)
        posix_spawn_file_actions_adddup2(&files, 1, 2)
        var argv = ([path] + args).map { strdup($0) } + [nil]
        var envp = environment.map { strdup("\($0.key)=\($0.value)") } + [nil]
        defer { argv.forEach { free($0) }; envp.forEach { free($0) } }
        var pid: pid_t = 0
        let bad = posix_spawn(&pid, path, &files, &how, &argv, &envp)
        if bad != 0 { return (127, "liberoxs: \(path): \(String(cString: strerror(bad)))") }
        var told = 0, status: Int32 = 0
        while true {
            let ended = waitpid(pid, &status, WNOHANG) != 0
            if let said, let all = try? String(contentsOf: file, encoding: .utf8) {
                let lines = all.components(separatedBy: "\n").dropLast()
                for line in lines.dropFirst(told) { await said(line) }
                told = lines.count
            }
            if ended { break }
            try? await Task.sleep(for: .milliseconds(args.first == "--envs" ? 20 : 200))
        }
        let text = (try? String(decoding: Data(contentsOf: file), as: UTF8.self)) ?? ""
        return (status & 0x7F == 0 ? (status >> 8) & 0xFF : 128 + (status & 0x7F), text)
    }

    /// Of what it printed, the last thing it said that is about a failure
    static func reason(_ text: String) -> String? {
        let notes = ["is not from the latest build", "until then with one processor", "from the built image", "is a copy of"]
        return text.components(separatedBy: "\n")
            .filter { $0.hasPrefix("liberoxs: ") && !notes.contains(where: $0.contains) }
            .last.map { String($0.dropFirst(10)) }
    }
}

// MARK: what there is

struct Profile: Identifiable, Equatable {
    enum State: String { case stopped, running, updating, growing }
    let name: String
    let state: State
    let mode: String        // desktop, apps, window, terminal; "": not known
    let pid: pid_t
    let bytes: Int64
    let used: Date
    let current: Bool       // from the latest build
    let slow: Bool          // so old that it runs with one processor
    let disk: String
    let cpus: Int, memory: Int, size: Int   // memory in MB; of the disk in GB, 0: an old one, kept in memory
    var id: String { name }
    var title: String { name }
    var arguments: [String] { ["--env", name] }

    init?(_ line: String) {
        let f = line.components(separatedBy: "\t")
        guard f.count == 10, let s = State(rawValue: f[1]) else { return nil }
        name = f[0]; state = s
        let how = f[2].split(separator: " ")
        pid = how.first.flatMap { pid_t($0) } ?? 0
        mode = how.count == 2 ? String(how[1]) : ""
        bytes = (Int64(f[3]) ?? 0) << 10
        used = Date(timeIntervalSince1970: Double(f[4]) ?? 0)
        current = f[5] == "1"; slow = f[5] == "-1"; disk = f[6]
        cpus = Int(f[7]) ?? 2; memory = Int(f[8]) ?? 2048; size = Int(f[9]) ?? 0
    }
}

struct Program: Identifiable, Equatable {
    let name: String, folder: String, command: String
    let icon: CGImage?
    var symbol = "app"
    var id: String { command + "\n" + folder + "\n" + name }

    /// DISK.programs: struct agent_menu for each (host/kagent.h, kept by host/kscreen.c)
    static func read(_ disk: String) -> [Program]? {
        guard let d = try? Data(contentsOf: URL(filePath: disk + ".programs")) else { return nil }
        let head = 1812
        var all: [Program] = [], at = 0
        func text(_ from: Int, _ count: Int) -> String {
            let units = (0..<count).map { UInt16(d[at + from + $0 * 2]) | UInt16(d[at + from + $0 * 2 + 1]) << 8 }
            return String(decoding: units.prefix { $0 != 0 }, as: UTF16.self)
        }
        while at + head <= d.count {
            let side = Int(d[at + 1808]) | Int(d[at + 1809]) << 8
            guard side <= 1024, at + head + side * side * 4 <= d.count else { break }
            var icon: CGImage?
            if side > 0, let from = CGDataProvider(data: d.subdata(in: at + head ..< at + head + side * side * 4) as CFData) {
                icon = CGImage(width: side, height: side, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: side * 4,
                               space: CGColorSpace(name: CGColorSpace.sRGB)!,
                               bitmapInfo: [.byteOrder32Little, CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedFirst.rawValue)],
                               provider: from, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
            }
            all.append(Program(name: text(8, 64), folder: text(136, 64), command: text(264, 772), icon: icon))
            at += head + side * side * 4
        }
        return all.isEmpty ? nil : all
    }

    /// until this Windows has told its own
    static let usual = [
        Program(name: "Calculator", folder: "", command: "calc.exe", icon: nil, symbol: "plus.forwardslash.minus"),
        Program(name: "Command Prompt", folder: "", command: "cmd.exe", icon: nil, symbol: "terminal"),
        Program(name: "Explorer", folder: "", command: "explorer.exe", icon: nil, symbol: "folder"),
        Program(name: "Notepad", folder: "", command: "notepad.exe", icon: nil, symbol: "note.text"),
        Program(name: "Paint", folder: "", command: "mspaint.exe", icon: nil, symbol: "paintbrush"),
        Program(name: "Task Manager", folder: "", command: "taskmgr.exe", icon: nil, symbol: "chart.bar"),
    ]
}

struct Problem: Identifiable { let id = UUID(); let title: String, text: String }
enum Sheet: Identifiable { case new, copy(Profile), run(Profile), settings(Profile); var id: String { "\(self)" } }

@MainActor
final class Model: ObservableObject {
    @Published var profiles: [Profile] = []
    @Published var loaded = false
    @Published var selected: String?
    @Published var programs: [String: [Program]] = [:]     // nil: not told yet
    @Published var starting: [String: String] = [:]         // profile: what is on its way
    @Published var stopping: Set<String> = []
    @Published var updating: [String: String] = [:]         // profile: the last line
    @Published var problem: Problem?
    @Published var removing: Profile?
    @Published var sheet: Sheet?
    @Published var search = ""
    private var read: [String: Date] = [:]
    private var asking = false

    var current: Profile? { profiles.first { $0.name == selected } }
    func list(_ p: Profile) -> [Program] { programs[p.name] ?? Program.usual }

    func refresh() async {
        while asking { try? await Task.sleep(for: .milliseconds(20)) }     // what it finds may be from before a change
        asking = true
        defer { asking = false }
        let r = await Tool.run(["--envs", "--plain"])
        guard r.code == 0 else {
            if !loaded { problem = Problem(title: "liberoxs did not answer", text: r.text); loaded = true }
            return
        }
        let new = r.text.components(separatedBy: "\n").compactMap(Profile.init)
        for p in new {
            let when = (try? FileManager.default.attributesOfItem(atPath: p.disk + ".programs"))?[.modificationDate] as? Date
            if when != read[p.name] || when == nil {
                let l = when == nil ? nil : Program.read(p.disk)?.sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
                if l != programs[p.name] { programs[p.name] = l }
                read[p.name] = when
            }
            if p.state != .running { stopping.remove(p.name) }
        }
        if new != profiles { profiles = new }
        if current == nil { selected = profiles.first?.name }
        loaded = true
    }

    /// In a test, the environments in ~/.liberoxs are the user's own: hands off
    private func allowed() -> Bool {
        if Tool.script == nil || ProcessInfo.processInfo.environment["LIBEROXS_HOME"] != nil { return true }
        print("manager: a test needs LIBEROXS_HOME")
        return false
    }

    private func start(_ p: Profile, _ what: String, _ args: [String]) {
        guard allowed(), starting[p.name] == nil else { return }
        starting[p.name] = what
        Task {
            var tries = 0
            while true {
                let r = await withTaskGroup(of: (Int32, String)?.self) { group in
                    // it ends when Windows does: after a while it is not "starting" any more
                    let clear = Task { try? await Task.sleep(for: .seconds(6)); if !Task.isCancelled { self.starting[p.name] = nil; await self.refresh() } }
                    let r = await Tool.run(p.arguments + args)
                    clear.cancel()
                    return r
                }
                if r.code == 75, tries < 40 {   // that Windows is just ending
                    tries += 1
                    try? await Task.sleep(for: .milliseconds(300))
                    continue
                }
                starting[p.name] = nil
                if ![0, 76, 130, 143].contains(r.code), let why = Tool.reason(r.text) { problem = Problem(title: "\(what) could not be opened", text: why) }
                break
            }
            await refresh()
        }
    }
    func open(_ program: Program, in p: Profile) { start(p, program.name, ["--app", program.command]) }
    func open(command: String, in p: Profile) { start(p, command, ["--app", command]) }

    func desktop(_ p: Profile) {
        if p.state == .running {        // to the front: its window is a child of the one that runs Windows
            for app in NSWorkspace.shared.runningApplications where parent(app.processIdentifier) == p.pid && p.pid != 0 {
                NSApp.yieldActivation(to: app)
                app.activate(options: .activateAllWindows)
            }
            return
        }
        start(p, "The desktop", ["--desktop"])
    }
    private func parent(_ pid: pid_t) -> pid_t {
        var info = proc_bsdinfo()
        return proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, Int32(MemoryLayout<proc_bsdinfo>.size)) > 0 ? pid_t(info.pbi_ppid) : 0
    }

    func stop(_ p: Profile, now: Bool = false) {
        guard allowed() else { return }
        stopping.insert(p.name)
        Task {
            let r = await Tool.run(p.arguments + ["--stop"] + (now ? ["--now"] : []))
            if r.code != 0 { stopping.remove(p.name); problem = Problem(title: "\(p.title) was not shut down", text: Tool.reason(r.text) ?? r.text) }
            for _ in 0..<40 where stopping.contains(p.name) { try? await Task.sleep(for: .milliseconds(500)); await refresh() }
            stopping.remove(p.name)     // perhaps a program asks whether to save
        }
    }

    func update(_ p: Profile) {
        guard allowed(), updating[p.name] == nil else { return }
        updating[p.name] = "Starting the update…"
        Task {
            let r = await Tool.run(p.arguments + ["--update"]) { line in
                if line.hasPrefix("liberoxs: ") { self.updating[p.name] = String(line.dropFirst(10)) }
            }
            updating[p.name] = nil
            if r.code != 0 { problem = Problem(title: "\(p.title) was not updated", text: Tool.reason(r.text) ?? r.text) }
            await refresh()
        }
    }

    func remove(_ p: Profile) {
        guard allowed() else { return }
        Task {
            let r = await Tool.run(p.arguments + ["--remove"])
            if r.code != 0 { problem = Problem(title: "\(p.title) was not removed", text: Tool.reason(r.text) ?? r.text) }
            await refresh()
        }
    }

    /// Processors, GB of memory, GB of disk: what is to change. What went wrong, or nil
    func set(_ p: Profile, _ values: [String]) async -> String? {
        guard allowed() else { return "not in a test" }
        let r = await Tool.run(p.arguments + values.flatMap { ["--set", $0] })
        await refresh()
        return r.code == 0 ? nil : Tool.reason(r.text) ?? r.text
    }

    /// what went wrong, or nil
    func make(_ name: String, from: Profile?, _ values: [String] = []) async -> String? {
        guard allowed() else { return "not in a test" }
        let r = await Tool.run(["--env", name] + (from.map { ["--from", $0.name] } ?? []) + ["--new"] + values.flatMap { ["--set", $0] })
        await refresh()
        if r.code == 0 { selected = name; return nil }
        return Tool.reason(r.text) ?? r.text
    }
    func badName(_ s: String) -> String? {
        if s.isEmpty { return "" }
        if s.hasPrefix(".") || s.hasPrefix("-") || s.count > 40 || s.contains(where: { !($0.isASCII && ($0.isLetter || $0.isNumber || "._-".contains($0))) }) {
            return "Use letters, digits, “.”, “-” and “_”."
        }
        if profiles.contains(where: { $0.name.lowercased() == s.lowercased() }) { return "There is one with this name already." }
        return nil
    }
}

// MARK: the window

struct Main: View {
    @ObservedObject var model: Model
    var body: some View {
        NavigationSplitView {
            // the list lets go of its selection when its rows change, or at a click beside them: one is always selected here
            List(selection: Binding(get: { model.selected }, set: { if let n = $0 { model.selected = n } })) {
                Section("Your Windows") {
                    ForEach(model.profiles) { p in
                        Row(model: model, profile: p).tag(p.name).contextMenu { Actions(model: model, profile: p) }
                    }
                }
            }
            .navigationSplitViewColumnWidth(min: 190, ideal: 220)
            .safeAreaInset(edge: .bottom) {
                Button { model.sheet = .new } label: { Label("New Environment…", systemImage: "plus") }
                    .buttonStyle(.borderless).padding(12).frame(maxWidth: .infinity, alignment: .leading)
            }
        } detail: {
            if let p = model.current { Detail(model: model, profile: p) }
            else if !model.loaded { ProgressView() }
            else {
                ContentUnavailableView {
                    Label("No environments yet", systemImage: "macwindow")
                } description: {
                    Text("An environment is a Windows with a disk, programs and accounts of its own.")
                } actions: {
                    Button("New Environment…") { model.sheet = .new }.buttonStyle(.borderedProminent)
                }
            }
        }
        .frame(minWidth: 720, minHeight: 460)
        .sheet(item: $model.sheet) { s in
            switch s {
            case .new: NewSheet(model: model, from: nil)
            case .copy(let p): NewSheet(model: model, from: p)
            case .run(let p): RunSheet(model: model, profile: p)
            case .settings(let p): SettingsSheet(model: model, profile: p)
            }
        }
        .alert(item: $model.problem) { Alert(title: Text($0.title), message: Text($0.text)) }
        .confirmationDialog("Remove “\(model.removing?.title ?? "")”?", isPresented: Binding(get: { model.removing != nil }, set: { if !$0 { model.removing = nil } }),
                            presenting: model.removing) { p in
            Button("Move to Trash", role: .destructive) { model.remove(p) }
        } message: { _ in Text("Its programs, accounts and files go to the Mac’s Trash. You can put them back until you empty it.") }
    }
}

struct Row: View {
    @ObservedObject var model: Model
    let profile: Profile
    var body: some View {
        HStack {
            Image(systemName: "macwindow").foregroundStyle(.secondary).frame(width: 20)
            Text(profile.title).lineLimit(1)
            Spacer()
            if model.updating[profile.name] != nil || model.stopping.contains(profile.name) || model.starting[profile.name] != nil { ProgressView().controlSize(.mini) }
            else if profile.state == .running { Circle().fill(.green).frame(width: 8, height: 8).help("Running") }
        }
    }
}

/// what can be done with a profile, beside opening something in it
struct Actions: View {
    @ObservedObject var model: Model
    let profile: Profile
    var off: Bool { profile.state != .stopped || model.updating[profile.name] != nil }
    var body: some View {
        Button("Run a Command…") { model.sheet = .run(profile) }.disabled(model.updating[profile.name] != nil)
        Button("Settings…") { model.sheet = .settings(profile) }.disabled(model.updating[profile.name] != nil || [.updating, .growing].contains(profile.state))
        Divider()
        Button("Update Windows") { model.update(profile) }.disabled(off || profile.current)
        Button("Make a Copy…") { model.sheet = .copy(profile) }.disabled(off)
        Button("Show in Finder") { NSWorkspace.shared.activateFileViewerSelecting([URL(filePath: profile.disk)]) }
        Divider()
        Button("Shut Down Without Asking") { model.stop(profile, now: true) }.disabled(profile.state != .running)
        Button("Remove…", role: .destructive) { model.removing = profile }.disabled(off)
    }
}

struct Detail: View {
    @ObservedObject var model: Model
    let profile: Profile

    var status: String {
        if model.stopping.contains(profile.name) { return "Shutting down…" }
        if let what = model.starting[profile.name] { return "Opening \(what == "The desktop" ? "the desktop" : what)…" }
        switch profile.state {
        case .updating: return "Being updated"
        case .growing: return "Its disk is being made larger"
        case .stopped: return "Off. Last used \(profile.used.formatted(date: .abbreviated, time: .shortened)). \(ByteCountFormatter.string(fromByteCount: profile.bytes, countStyle: .file)) on this Mac"
        case .running:
            switch profile.mode {
            case "desktop", "window": return "Running, with the desktop open. Programs open there"
            case "apps": return "Running. To open the desktop, shut down first"
            case "terminal": return "Running in a terminal. Close it there first"
            default: return "Running"
            }
        }
    }
    var machine: String {
        "\(profile.slow ? 1 : profile.cpus) processor\(profile.slow || profile.cpus == 1 ? "" : "s"), \(memoryText(profile.memory)) of memory" + (profile.size > 0 ? ", \(profile.size) GB disk" : "")
    }
    var busy: Bool { model.updating[profile.name] != nil || [.updating, .growing].contains(profile.state) || model.stopping.contains(profile.name) }
    var shown: [Program] { model.list(profile).filter { model.search.isEmpty || $0.name.localizedCaseInsensitiveContains(model.search) } }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 20) {
                HStack(alignment: .center) {
                    VStack(alignment: .leading, spacing: 4) {
                        Text(profile.title).font(.largeTitle.bold())
                        Text(status).foregroundStyle(.secondary)
                        Button { model.sheet = .settings(profile) } label: { Text(machine) }
                            .buttonStyle(.link).disabled(busy).help("Change them")
                    }
                    Spacer()
                    if profile.state == .running {
                        Button("Shut Down") { model.stop(profile) }.controlSize(.large).disabled(busy || profile.mode == "terminal")
                    }
                    Button(profile.state == .running && profile.mode != "apps" ? "Show Desktop" : "Open Desktop") { model.desktop(profile) }
                        .buttonStyle(.borderedProminent).controlSize(.large)
                        .disabled(busy || model.starting[profile.name] != nil || (profile.state == .running && !["desktop", "window"].contains(profile.mode)))
                    Menu { Actions(model: model, profile: profile) } label: { Image(systemName: "ellipsis.circle") }
                        .menuStyle(.borderlessButton).menuIndicator(.hidden).fixedSize().help("More")
                }
                if let line = model.updating[profile.name] {
                    Note(symbol: nil, text: "Updating Windows. This can take a minute or two; your programs, accounts and files stay.\n\(line)")
                } else if !profile.current {
                    HStack {
                        Note(symbol: "arrow.down.circle", text: (profile.slow ? "This Windows is from an older build and runs with one processor. " : "There is a newer build of Windows. ") + "The update keeps your programs, accounts and files.")
                        Button("Update") { model.update(profile) }.disabled(profile.state != .stopped).help(profile.state == .running ? "Shut it down first" : "")
                    }
                }
                HStack {
                    Text("Programs").font(.title2.bold())
                    Spacer()
                    TextField("Search", text: $model.search).textFieldStyle(.roundedBorder).frame(width: 180)
                        .onSubmit { if let p = shown.first, !busy { model.open(p, in: profile) } }
                }
                if model.programs[profile.name] == nil {
                    Text("All programs of this Windows are listed here once it has been open for a few seconds.").font(.callout).foregroundStyle(.secondary)
                }
                LazyVGrid(columns: [GridItem(.adaptive(minimum: 104), spacing: 8)], spacing: 8) {
                    ForEach(shown) { p in Tile(program: p) { model.open(p, in: profile) } }
                }
                .disabled(busy || profile.mode == "terminal")
                if shown.isEmpty { Text("No program is called that.").foregroundStyle(.secondary) }
            }
            .padding(24)
        }
        .navigationTitle(profile.title)
    }
}

struct Note: View {
    let symbol: String?, text: String
    var body: some View {
        HStack(alignment: .top) {
            if let symbol { Image(systemName: symbol).foregroundStyle(.tint) } else { ProgressView().controlSize(.small) }
            Text(text).fixedSize(horizontal: false, vertical: true)
        }
        .frame(maxWidth: .infinity, alignment: .leading).padding(12)
        .background(.quaternary.opacity(0.5), in: RoundedRectangle(cornerRadius: 8))
    }
}

struct Tile: View {
    let program: Program
    let open: () -> Void
    @State private var over = false
    var body: some View {
        Button(action: open) {
            VStack(spacing: 6) {
                Group {
                    if let i = program.icon { Image(decorative: i, scale: 2).resizable() }
                    else { Image(systemName: program.symbol).resizable().scaledToFit().padding(6).foregroundStyle(.secondary) }
                }
                .frame(width: 48, height: 48)
                Text(program.name).font(.callout).multilineTextAlignment(.center).lineLimit(2, reservesSpace: true)
            }
            .padding(8).frame(maxWidth: .infinity)
            .background(over ? AnyShapeStyle(.quaternary) : AnyShapeStyle(.clear), in: RoundedRectangle(cornerRadius: 8))
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain).onHover { over = $0 }.help("Open \(program.name)")
    }
}

struct NewSheet: View {
    @ObservedObject var model: Model
    let from: Profile?
    @Environment(\.dismiss) private var dismiss
    @State private var name = ""
    @State private var share: Share
    @State private var working = false
    @State private var wrong: String?

    init(model: Model, from: Profile?) {
        self.model = model; self.from = from
        _share = State(initialValue: Share(from))
    }
    var bad: String? { model.badName(name) }
    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(from.map { "Copy “\($0.title)”" } ?? "New Environment").font(.title2.bold())
            Text(from == nil ? "Another Windows, fresh, with programs, accounts and files of its own."
                             : "Another Windows with everything that is in this one. After that the two are apart.")
                .foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            TextField("Name", text: $name).textFieldStyle(.roundedBorder).onSubmit(make)
            Text(wrong ?? bad ?? " ").font(.callout).foregroundStyle(.red).fixedSize(horizontal: false, vertical: true)
            SharePickers(share: $share, was: Share(from)).disabled(working)
            Text("This Mac has \(ProcessInfo.processInfo.processorCount) processors and \(Share.mac) GB of memory. Windows takes memory and disk only as it uses them. All of this can be changed later, but a disk can only become larger.")
                .font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            HStack {
                if working { ProgressView().controlSize(.small); Text(from == nil ? "Windows is setting itself up…" : "Copying…").font(.callout) }
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction).disabled(working)
                Button(from == nil ? "Create" : "Copy", action: make).keyboardShortcut(.defaultAction).disabled(working || bad != nil)
            }
        }
        .padding(20).frame(width: 420)
        .interactiveDismissDisabled(working)
    }
    func make() {
        guard bad == nil, !working else { return }
        working = true
        Task {
            wrong = await model.make(name, from: from, share.changes(from: Share(from)))
            working = false
            if wrong == nil { dismiss() }
        }
    }
}

/// How much of the Mac a Windows gets: processors, MB of memory, GB of disk (0: an old one, kept in memory, which cannot grow)
struct Share: Equatable {
    var cpus = 2, memory = 2048, size = 64      // a new one, as tools/liberoxs makes it
    init(_ p: Profile?) { if let p { cpus = p.cpus; memory = p.memory; size = p.size } }
    static var mac: Int { Int(ProcessInfo.processInfo.physicalMemory >> 30) }
    /// for --set
    func changes(from was: Share) -> [String] {
        (cpus != was.cpus ? ["cpus=\(cpus)"] : []) + (memory != was.memory ? ["memory=\(memory >> 10)"] : []) + (size != was.size ? ["disk=\(size)"] : [])
    }
}

struct SharePickers: View {
    @Binding var share: Share
    let was: Share
    var diskFixed = false
    private var memories: [Int] {      // as tools/liberoxs allows
        Set([1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128].filter { $0 <= Share.mac * 3 / 4 }.map { $0 << 10 } + [was.memory]).sorted()
    }
    private var sizes: [Int] { [was.size] + [128, 256, 512, 1024, 2000].filter { $0 > was.size } }
    var body: some View {
        Form {
            Picker("Processors", selection: $share.cpus) { ForEach(1...8, id: \.self) { Text("\($0)") } }
            Picker("Memory", selection: $share.memory) { ForEach(memories, id: \.self) { Text(memoryText($0)) } }
            if was.size > 0 {
                Picker("Disk", selection: $share.size) { ForEach(sizes, id: \.self) { Text(String($0) + " GB") } }.disabled(diskFixed)
            }
        }
    }
}

func memoryText(_ mb: Int) -> String { mb % 1024 == 0 ? "\(mb >> 10) GB" : "\(mb) MB" }

/// How much of the Mac a Windows gets. Processors and memory count from its next start; the disk needs it off, and only grows.
struct SettingsSheet: View {
    @ObservedObject var model: Model
    let profile: Profile
    @Environment(\.dismiss) private var dismiss
    @State private var share: Share
    @State private var working = false
    @State private var wrong: String?

    init(model: Model, profile: Profile) {
        self.model = model; self.profile = profile
        _share = State(initialValue: Share(profile))
    }
    private var state: Profile.State { model.profiles.first { $0.name == profile.name }?.state ?? profile.state }
    private var changes: [String] { share.changes(from: Share(profile)) }
    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("Settings of “\(profile.title)”").font(.title2.bold())
            SharePickers(share: $share, was: Share(profile), diskFixed: state != .stopped).disabled(working)
            VStack(alignment: .leading, spacing: 6) {
                Text("This Mac has \(ProcessInfo.processInfo.processorCount) processors and \(Share.mac) GB of memory. Windows takes memory as it uses it, up to this.")
                if profile.size > 0 { Text("A disk can only become larger. It takes room on the Mac only for what is on it." + (state == .running ? " Shut Windows down to change it." : "")) }
                else { Text("This Windows is from before 24 December 2026. Its disk is small, kept in memory, and cannot grow. A new environment has 64 GB.") }
                if state == .running { Text("Processors and memory change when Windows is next started.") }
            }
            .font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            if let wrong { Text(wrong).font(.callout).foregroundStyle(.red).fixedSize(horizontal: false, vertical: true) }
            HStack {
                if working { ProgressView().controlSize(.small); if share.size != profile.size { Text("Making the disk larger…").font(.callout) } }
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction).disabled(working)
                Button("Save", action: save).keyboardShortcut(.defaultAction).disabled(working || changes.isEmpty)
            }
        }
        .padding(20).frame(width: 420)
        .interactiveDismissDisabled(working)
    }
    func save() {
        guard !working, !changes.isEmpty else { return }
        working = true
        Task {
            wrong = await model.set(profile, changes)
            working = false
            if wrong == nil { dismiss() }
        }
    }
}

struct RunSheet: View {
    @ObservedObject var model: Model
    let profile: Profile
    @Environment(\.dismiss) private var dismiss
    @State private var command = ""
    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("Run a Command").font(.title2.bold())
            Text("A program of “\(profile.title)”, with anything it takes, such as notepad C:\\notes.txt").foregroundStyle(.secondary)
            TextField("Command", text: $command).textFieldStyle(.roundedBorder).onSubmit(run)
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Run", action: run).keyboardShortcut(.defaultAction).disabled(command.trimmingCharacters(in: .whitespaces).isEmpty)
            }
        }
        .padding(20).frame(width: 420)
    }
    func run() {
        let c = command.trimmingCharacters(in: .whitespaces)
        if c.isEmpty { return }
        model.open(command: c, in: profile)
        dismiss()
    }
}

// MARK: the app

@main
struct Manager: App {
    @StateObject private var model = Model()
    @NSApplicationDelegateAdaptor(Delegate.self) private var delegate
    var body: some Scene {
        Window("Liberoxs Manager", id: "main") {
            Main(model: model)
                .task {
                    if let s = Tool.script { Task { await Script.play(s, model) } }
                    while !Task.isCancelled {       // often enough to follow what is started elsewhere
                        if NSApp.isActive || Tool.script != nil || !model.loaded { await model.refresh() }
                        try? await Task.sleep(for: .seconds(2))
                    }
                }
        }
        .defaultSize(width: 900, height: 620)
        .commands {
            CommandGroup(replacing: .newItem) { Button("New Environment…") { model.sheet = .new }.keyboardShortcut("n") }
            CommandMenu("Windows") {
                if let p = model.current { Actions(model: model, profile: p) }
            }
        }
    }
}

final class Delegate: NSObject, NSApplicationDelegate {
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

@MainActor
enum Script {
    static func play(_ script: String, _ model: Model) async {
        setvbuf(stdout, nil, _IOLBF, 0)
        while !model.loaded { try? await Task.sleep(for: .milliseconds(100)) }
        for one in script.components(separatedBy: ";") {
            let w = one.trimmingCharacters(in: .whitespaces).components(separatedBy: " "), rest = w.dropFirst().joined(separator: " ")
            // with no environment yet, only what needs none
            if model.current == nil && !["new", "wait", "print", "quit", "snapshot", "click"].contains(w[0]) && one.trimmingCharacters(in: .whitespaces) != "sheet new" { continue }
            let p = model.current ?? Profile("\tstopped\t\t0\t0\t1\t\t2\t2048\t64")!
            switch w[0] {
            case "select": model.selected = rest
            case "open": if let x = model.list(p).first(where: { $0.name == rest }) { model.open(x, in: p) } else { print("manager: no program \(rest)") }
            case "run": model.open(command: rest, in: p)
            case "desktop": model.desktop(p)
            case "stop": model.stop(p)
            case "stopnow": model.stop(p, now: true)
            case "update": model.update(p)
            case "new": print("manager: new \(rest): \(await model.make(w.count > 1 ? w[1] : "", from: nil, Array(w.dropFirst(2))) ?? "made")")
            case "copy": print("manager: copy \(rest): \(await model.make(w.count > 1 ? w[1] : "", from: p, Array(w.dropFirst(2))) ?? "made")")
            case "remove": model.remove(p)
            case "set": print("manager: set \(rest): \(await model.set(p, Array(w.dropFirst())) ?? "done")")
            case "search": model.search = rest
            case "sheet":
                model.sheet = rest == "new" ? .new : rest == "copy" ? .copy(p) : rest == "run" ? .run(p) : rest == "settings" ? .settings(p) : nil
                model.removing = rest == "remove" ? p : nil
            case "wait": try? await Task.sleep(for: .milliseconds(Int((Double(rest) ?? 0) * 1000)))
            case "until":       // a state, or "running apps"; at most 150 s
                let from = Date()
                while -from.timeIntervalSinceNow < 150, let q = model.current, !(q.state.rawValue == w[1] && (w.count < 3 || q.mode == w[2]) && model.updating[q.name] == nil) {
                    try? await Task.sleep(for: .milliseconds(100))
                    await model.refresh()
                }
                print(String(format: "manager: \(rest) after %.1f s", -from.timeIntervalSinceNow))
            case "print":
                for q in model.profiles { print("manager: \(q.name) \(q.state) \(q.mode) current \(q.current) \(q.cpus) cpus \(q.memory) MB disk \(q.size) programs \(model.programs[q.name]?.count ?? -1) \(q.name == model.selected ? "*" : "")") }
                if let x = model.problem { print("manager: problem: \(x.title): \(x.text)"); model.problem = nil }
            case "snapshot":
                guard let window = NSApp.windows.first(where: { $0.isVisible && $0.canBecomeMain }) else { break }
                let shown = window.attachedSheet ?? window
                guard let v = shown.contentView?.superview ?? shown.contentView, let r = v.bitmapImageRepForCachingDisplay(in: v.bounds) else { break }
                v.cacheDisplay(in: v.bounds, to: r)
                try? r.representation(using: .png, properties: [:])?.write(to: URL(filePath: rest))
                func table(_ v: NSView) -> NSView? { v is NSTableView ? v : v.subviews.lazy.compactMap(table).first }
                if let t = table(v), let r = t.bitmapImageRepForCachingDisplay(in: t.bounds) {      // the sidebar is not in the picture
                    t.cacheDisplay(in: t.bounds, to: r)
                    try? r.representation(using: .png, properties: [:])?.write(to: URL(filePath: rest + ".side.png"))
                }
            case "click":       // X Y from the top left of the window or its sheet, in points
                guard let window = NSApp.windows.first(where: { $0.isVisible && $0.canBecomeMain }), w.count == 3, let x = Double(w[1]), let y = Double(w[2]) else { break }
                let on = window.attachedSheet ?? window
                for (n, type) in [NSEvent.EventType.leftMouseDown, .leftMouseUp].enumerated() {
                    if let e = NSEvent.mouseEvent(with: type, location: NSPoint(x: x, y: on.frame.height - y), modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime,
                                                  windowNumber: on.windowNumber, context: nil, eventNumber: n, clickCount: 1, pressure: n == 0 ? 1 : 0) { NSApp.postEvent(e, atStart: false) }
                }
                try? await Task.sleep(for: .milliseconds(300))
            case "quit": NSApp.terminate(nil)
            default: print("manager: no command \(w[0])")
            }
        }
    }
}
