// SPDX-License-Identifier: GPL-3.0-or-later
//
// Liberoxs Manager: the Windows there are on this Mac (environments, tools/liberoxs --env), their programs, and what
// one does with them, to click on. All of it is done by tools/liberoxs; what is started goes on when this app is quit.
// It looks like Linoxs Manager (linoxs, app/Linoxs.swift), on purpose: what changes here should stay like that one. It is
// in the menu bar too, also with its window closed.
//
// For tests, LIBEROXS_MANAGER_SCRIPT: commands separated by ';':
//   select NAME | open PROGRAM | desktop | stop | stopnow | update | new NAME [cpus=N memory=GB disk=GB network=on|off …] | copy NAME [the same] | remove | search TEXT | sheet new|copy|remove|run|settings | set cpus=N memory=GB disk=GB
//   menu (what the menu bar's menu has) | menu NAME/ACTION | menu BUTTON | click X Y | close | wait SECONDS | until STATE | snapshot FILE.png | print | quit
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
    let network: Bool, clipboard: Bool, writes: Bool    // its rules; writes: it may change the Mac's files it is given
    var id: String { name }
    var title: String { name }
    var arguments: [String] { ["--env", name] }

    init?(_ line: String) {
        let f = line.components(separatedBy: "\t")
        guard f.count == 13, let s = State(rawValue: f[1]) else { return nil }
        name = f[0]; state = s
        let how = f[2].split(separator: " ")
        pid = how.first.flatMap { pid_t($0) } ?? 0
        mode = how.count == 2 ? String(how[1]) : ""
        bytes = (Int64(f[3]) ?? 0) << 10
        used = Date(timeIntervalSince1970: Double(f[4]) ?? 0)
        current = f[5] == "1"; slow = f[5] == "-1"; disk = f[6]
        cpus = Int(f[7]) ?? 2; memory = Int(f[8]) ?? 2048; size = Int(f[9]) ?? 0
        network = f[10] == "1"; clipboard = f[11] == "1"; writes = f[12] == "1"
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

    /// what is being done with it, if anything
    func working(_ p: Profile) -> String? {
        if stopping.contains(p.name) { return "Shutting down…" }
        if let what = starting[p.name] { return "Opening \(what == "The desktop" ? "the desktop" : what)…" }
        if updating[p.name] != nil || p.state == .updating { return "Being updated…" }
        return p.state == .growing ? "Its disk is being made larger…" : nil
    }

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
            Task {
                if !NSApp.isActive {    // from the menu bar: only the active app can hand that on
                    NSApp.activate()
                    for _ in 0..<20 where !NSApp.isActive { try? await Task.sleep(for: .milliseconds(25)) }
                }
                for app in NSWorkspace.shared.runningApplications where parent(app.processIdentifier) == p.pid && p.pid != 0 {
                    NSApp.yieldActivation(to: app)
                    app.activate(options: .activateAllWindows)
                }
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

    static func making(_ name: String, from: Profile?, _ values: [String]) -> [String] {
        ["--env", name] + (from.map { ["--from", $0.name] } ?? []) + ["--new"] + values.flatMap { ["--set", $0] }
    }
    /// what went wrong, or nil
    func make(_ name: String, from: Profile?, _ values: [String] = []) async -> String? {
        guard allowed() else { return "not in a test" }
        let r = await Tool.run(Self.making(name, from: from, values))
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
                ForEach(model.profiles) { p in
                    Row(model: model, profile: p).tag(p.name).contextMenu { Actions(model: model, profile: p) }
                }
            }
            .navigationSplitViewColumnWidth(min: 200, ideal: 240)
            .toolbar {
                ToolbarItem { Button { model.sheet = .new } label: { Label("New Environment", systemImage: "plus") }.help("New Environment…") }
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
        .safeAreaInset(edge: .bottom) {
            if let p = model.problem {
                HStack {
                    Image(systemName: "exclamationmark.triangle").foregroundStyle(.orange)
                    Text("\(p.title): \(p.text)").lineLimit(3).textSelection(.enabled)
                    Spacer()
                    Button("OK") { model.problem = nil }
                }.padding(10).background(.bar)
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
            Image(systemName: "macwindow").foregroundStyle(.secondary)
            VStack(alignment: .leading) {
                Text(profile.title).lineLimit(1)
                Text(about).font(.caption).foregroundStyle(.secondary).lineLimit(1)
            }
            Spacer()
            if model.working(profile) != nil { ProgressView().controlSize(.mini) }
            else {
                Circle().fill(profile.state == .running ? Color.green : .secondary.opacity(0.3)).frame(width: 8, height: 8)
                    .help(profile.state == .running ? "Running" : "Stopped")
            }
        }
    }
    var about: String {
        if let w = model.working(profile) { return w }
        if profile.state == .running { return ["desktop", "window"].contains(profile.mode) ? "Desktop open" : profile.mode == "terminal" ? "In a terminal" : "Running" }
        return "Used \(profile.used.formatted(date: .abbreviated, time: .omitted))"
    }
}

/// what can be done with a profile, beside opening something in it
struct Actions: View {
    @ObservedObject var model: Model
    let profile: Profile
    var settings = true     // the page has a button for them
    var off: Bool { profile.state != .stopped || model.updating[profile.name] != nil }
    var body: some View {
        Button("Run a Command…") { model.sheet = .run(profile) }.disabled(model.updating[profile.name] != nil)
        if settings { Button("Settings…") { model.sheet = .settings(profile) }.disabled(model.updating[profile.name] != nil || [.updating, .growing].contains(profile.state)) }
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
        if let w = model.working(profile) { return w }
        guard profile.state == .running else {
            return "Stopped — last used \(profile.used.formatted(date: .abbreviated, time: .omitted)), \(ByteCountFormatter.string(fromByteCount: profile.bytes, countStyle: .file))"
        }
        switch profile.mode {
        case "desktop", "window": return "Running — programs open on its desktop"
        case "apps": return "Running — shut down to open the desktop"
        case "terminal": return "Running in a terminal — close it there first"
        default: return "Running"
        }
    }
    var chips: some View {
        let n = profile.slow ? 1 : profile.cpus
        return HStack(spacing: 18) {
            Label(memoryText(profile.memory), systemImage: "memorychip")
            Label("\(n) CPU\(n == 1 ? "" : "s")", systemImage: "cpu")
            if profile.size > 0 { Label("\(profile.size) GB disk", systemImage: "internaldrive") }
            if !profile.network { Label("No network", systemImage: "wifi.slash") }
            if !profile.writes { Label("Mac files read only", systemImage: "lock") }
            if !profile.clipboard { Label("Own clipboard", systemImage: "clipboard") }
        }
        .font(.caption).foregroundStyle(.secondary).labelStyle(.titleAndIcon)
    }
    var busy: Bool { model.updating[profile.name] != nil || [.updating, .growing].contains(profile.state) || model.stopping.contains(profile.name) }
    var shown: [Program] { model.list(profile).filter { model.search.isEmpty || $0.name.localizedCaseInsensitiveContains(model.search) } }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                header
                if let line = model.updating[profile.name] {
                    Card(symbol: nil, title: "Updating Windows", text: "This can take a minute or two; your programs, accounts and files stay.\n\(line)")
                } else if !profile.current {
                    Card(symbol: "arrow.down.circle.fill", title: profile.slow ? "This Windows is from an older build and runs with one CPU." : "There is a newer build of Windows.",
                         text: "The update keeps your programs, accounts and files." + (profile.state == .running ? " Shut it down first." : "")) {
                        Button("Update") { model.update(profile) }.disabled(profile.state != .stopped)
                    }
                }
                programs
            }
            .padding(24).frame(maxWidth: .infinity, alignment: .leading)
        }
        .navigationTitle(profile.title)
    }

    var header: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack(alignment: .top) {
                VStack(alignment: .leading, spacing: 4) {
                    Text(profile.title).font(.largeTitle.weight(.bold))
                    Text(status).foregroundStyle(.secondary)
                }
                Spacer()
                HStack(spacing: 10) {
                    if model.working(profile) != nil { ProgressView().controlSize(.small) }
                    if profile.state == .running {
                        Button("Shut Down") { model.stop(profile) }.disabled(busy || profile.mode == "terminal")
                    }
                    Button(profile.state == .running && profile.mode != "apps" ? "Show Desktop" : "Open Desktop") { model.desktop(profile) }
                        .buttonStyle(.borderedProminent)
                        .disabled(busy || model.starting[profile.name] != nil || (profile.state == .running && !["desktop", "window"].contains(profile.mode)))
                    Button("Settings…") { model.sheet = .settings(profile) }.disabled(busy)
                    Menu { Actions(model: model, profile: profile, settings: false) } label: { Image(systemName: "ellipsis.circle").font(.title2) }
                        .menuStyle(.borderlessButton).help("More")
                }.fixedSize()
            }
            chips
        }
    }

    var programs: some View {
        VStack(alignment: .leading, spacing: 16) {
            HStack {
                Text("Programs").font(.title2.weight(.semibold))
                Spacer()
                TextField("Search", text: $model.search).textFieldStyle(.roundedBorder).frame(width: 220)
                    .onSubmit { if let p = shown.first, !busy { model.open(p, in: profile) } }
            }
            if model.programs[profile.name] == nil {
                Text("All programs of this Windows are listed here once it has been open for a few seconds.").font(.caption).foregroundStyle(.secondary)
            }
            if shown.isEmpty {
                Text("No programs match “\(model.search)”.").foregroundStyle(.secondary).padding(.vertical, 8)
            } else {
                LazyVGrid(columns: [GridItem(.adaptive(minimum: 108, maximum: 150), spacing: 16, alignment: .top)], alignment: .leading, spacing: 24) {
                    ForEach(shown) { p in Tile(program: p) { model.open(p, in: profile) }.help("Open \(p.name) in \(profile.title)") }
                }
                .disabled(busy || profile.mode == "terminal")
            }
        }
    }
}

/// Something to know about an environment, and a button for it. With no symbol: it is being done
struct Card<Action: View>: View {
    let symbol: String?, title: String, text: String
    @ViewBuilder var action: Action
    var body: some View {
        HStack(spacing: 12) {
            if let symbol { Image(systemName: symbol).font(.title2).foregroundStyle(.tint) } else { ProgressView().controlSize(.small) }
            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                Text(text).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            }
            Spacer()
            action
        }
        .padding(16).frame(maxWidth: .infinity, alignment: .leading)
        .background(.quaternary.opacity(0.5), in: RoundedRectangle(cornerRadius: 10))
    }
}
extension Card where Action == EmptyView {
    init(symbol: String?, title: String, text: String) { self.init(symbol: symbol, title: title, text: text) { EmptyView() } }
}

struct Tile: View {
    let program: Program
    let open: () -> Void
    var body: some View {
        Button(action: open) {
            VStack(spacing: 8) {
                Group {
                    if let i = program.icon { Image(decorative: i, scale: 2).resizable() }
                    else { Image(systemName: program.symbol).resizable().scaledToFit().padding(6).foregroundStyle(.secondary) }
                }
                .frame(width: 52, height: 52)
                Text(program.name).font(.callout).multilineTextAlignment(.center).lineLimit(2).fixedSize(horizontal: false, vertical: true)
            }
            .frame(maxWidth: .infinity).contentShape(Rectangle())
        }
        .buttonStyle(.plain)
    }
}

/// The command that a sheet's button runs, and what went wrong with it
struct Command: View {
    let words: [String]
    var wrong: String?
    var body: some View {
        Text((["tools/liberoxs"] + words).joined(separator: " ")).font(.caption.monospaced()).foregroundStyle(.secondary)
            .textSelection(.enabled).fixedSize(horizontal: false, vertical: true)
        if let wrong { Label(wrong, systemImage: "exclamationmark.triangle").textSelection(.enabled).fixedSize(horizontal: false, vertical: true) }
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
        VStack(alignment: .leading, spacing: 12) {
            Text(from.map { "Copy of \($0.title)" } ?? "New Environment").font(.headline)
            Form {
                TextField("Name", text: $name).onSubmit(make)
                Text(bad.flatMap { $0.isEmpty ? nil : $0 } ?? (from == nil ? "A fresh Windows, with programs, accounts and files of its own."
                                                                : "With everything that is in \(from!.title). After that the two are apart."))
                    .font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                ShareFields(share: $share, was: Share(from),
                            note: "A limit, not space taken (\(Share.free) GB free on the Mac).\nAt least \(Share(from).size) GB; it can grow later, never shrink.")
            }.disabled(working)
            Command(words: Model.making(name.isEmpty ? "NAME" : name, from: from, changes), wrong: wrong)
            HStack {
                if working { ProgressView().controlSize(.small); Text(from == nil ? "Windows is setting itself up…" : "Copying…").foregroundStyle(.secondary) }
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction).disabled(working)
                Button("Create", action: make).keyboardShortcut(.defaultAction).disabled(working || !valid)
            }
        }
        .padding(20).frame(width: 480)
        .interactiveDismissDisabled(working)
    }
    var changes: [String] { share.changes(from: Share(from)) }
    var valid: Bool { bad == nil && share.allowed(from: Share(from)) }
    func make() {
        guard valid, !working else { return }
        working = true
        Task {
            wrong = await model.make(name, from: from, changes)
            working = false
            if wrong == nil { dismiss() }
        }
    }
}

/// How much of the Mac a Windows gets: processors, MB of memory, GB of disk (0: an old one, kept in memory, which cannot grow); and its rules
struct Share: Equatable {
    var cpus = 2, memory = 2048, size = 64      // a new one, as tools/liberoxs makes it
    var network = true, clipboard = true, writes = true
    init(_ p: Profile?) {
        if let p { cpus = p.cpus; memory = p.memory; size = p.size; network = p.network; clipboard = p.clipboard; writes = p.writes }
    }
    static var mac: Int { Int(ProcessInfo.processInfo.physicalMemory >> 30) }
    /// What is free at once
    static var free: Int {
        let v = try? URL(filePath: NSHomeDirectory()).resourceValues(forKeys: [.volumeAvailableCapacityKey])
        return (v?.volumeAvailableCapacity ?? 0) >> 30
    }
    static let most = 2000      // GB of disk, as tools/liberoxs allows
    func allowed(from was: Share) -> Bool { size == was.size || size > was.size && size <= Share.most }
    /// for --set
    func changes(from was: Share) -> [String] {
        var all: [String] = []
        if cpus != was.cpus { all.append("cpus=\(cpus)") }
        if memory != was.memory { all.append("memory=\(memory >> 10)") }
        if size != was.size { all.append("disk=\(size)") }
        if network != was.network { all.append("network=" + (network ? "on" : "off")) }
        if clipboard != was.clipboard { all.append("clipboard=" + (clipboard ? "on" : "off")) }
        if writes != was.writes { all.append("files=" + (writes ? "write" : "read")) }
        return all
    }
}

struct ShareFields: View {
    @Binding var share: Share
    let was: Share
    var diskFixed = false
    let note: String    // about the disk
    private var memories: [Int] {      // as tools/liberoxs allows
        Set([1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128].filter { $0 <= Share.mac * 3 / 4 }.map { $0 << 10 } + [was.memory]).sorted()
    }
    var body: some View {
        Picker("Memory", selection: $share.memory) { ForEach(memories, id: \.self) { Text(memoryText($0)) } }
        Picker("CPUs", selection: $share.cpus) { ForEach(1...8, id: \.self) { Text("\($0)") } }
        if was.size > 0 {
            LabeledContent("Disk") {
                HStack {
                    TextField("Disk", value: $share.size, format: .number.grouping(.never)).frame(width: 70)
                        .multilineTextAlignment(.trailing).labelsHidden()
                    Text("GB")
                    Stepper("Disk", value: $share.size, in: was.size...max(Share.most, was.size), step: 8).labelsHidden()
                }
            }.disabled(diskFixed)
        }
        Text(note).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
        Divider()
        Toggle("Use the network", isOn: $share.network)
        Toggle("Share the Mac’s clipboard", isOn: $share.clipboard)
        Toggle("Change the Mac’s files it is given", isOn: $share.writes)
        Text("Files you share, drop or open. When off, Windows can only read them.").font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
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
        VStack(alignment: .leading, spacing: 12) {
            Text("Settings for \(profile.title)").font(.headline)
            Form { ShareFields(share: $share, was: Share(profile), diskFixed: state != .stopped, note: note) }.disabled(working)
            if state == .running { Text("It runs now: changes apply from its next start.").font(.caption).foregroundStyle(.secondary) }
            if !changes.isEmpty { Command(words: profile.arguments + changes.flatMap { ["--set", $0] }, wrong: wrong) }
            HStack {
                if working { ProgressView().controlSize(.small); Text(share.size != profile.size ? "Making the disk larger…" : "Applying…").foregroundStyle(.secondary) }
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction).disabled(working)
                Button("Apply", action: save).keyboardShortcut(.defaultAction).disabled(working || !valid)
            }
        }
        .padding(20).frame(width: 440)
        .interactiveDismissDisabled(working)
    }
    private var valid: Bool { !changes.isEmpty && share.allowed(from: Share(profile)) }
    private var note: String {
        if profile.size == 0 { return "Its disk is from before 24 December 2026: small, kept in memory,\nand it cannot grow. A new environment has 64 GB." }
        return state == .stopped ? "A limit, not space taken (\(Share.free) GB free on the Mac).\nIt can grow, never shrink." : "Shut it down to make the disk larger."
    }
    func save() {
        guard !working, valid else { return }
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
        VStack(alignment: .leading, spacing: 12) {
            Text("Run a Command in \(profile.title)").font(.headline)
            Form {
                TextField("Command", text: $command).onSubmit(run)
                Text("A program, with anything it takes, such as notepad C:\\notes.txt").font(.caption).foregroundStyle(.secondary)
            }
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Run", action: run).keyboardShortcut(.defaultAction).disabled(command.trimmingCharacters(in: .whitespaces).isEmpty)
            }
        }
        .padding(20).frame(width: 440)
    }
    func run() {
        let c = command.trimmingCharacters(in: .whitespaces)
        if c.isEmpty { return }
        model.open(command: c, in: profile)
        dismiss()
    }
}

// MARK: the menu bar

/// What the menu bar's menu has: those that run first, each with what can be done with it. A plain list, so that tests can print it.
enum BarItem {
    case header(String)
    case profile(Profile, label: String, actions: [String])
    case divider
    case button(String)
}

extension Model {
    var bar: [BarItem] {
        var items: [BarItem] = []
        if let p = problem { items += [.header("⚠ \(p.title)"), .divider] }
        if profiles.isEmpty { items.append(.header(loaded ? "No environments" : "…")) }
        let running = profiles.filter { $0.state == .running }, others = profiles.filter { $0.state != .running }
        for (heading, group) in [("Running", running), ("Stopped", others)] where !group.isEmpty {
            items.append(.header(heading))
            for p in group {
                if let w = working(p) { items.append(.header("\(p.title) — \(w)")); continue }
                var actions: [String] = []
                if p.state != .running || ["desktop", "window"].contains(p.mode) { actions.append(p.state == .running ? "Show Desktop" : "Open Desktop") }
                if p.mode != "terminal" { actions.append("Command Prompt") }
                if p.state == .running && p.mode != "terminal" { actions.append("Shut Down") }
                if actions.isEmpty { items.append(.header("\(p.title) — in a terminal")) } else { items.append(.profile(p, label: p.title, actions: actions)) }
            }
        }
        items.append(.divider)
        if stoppable.count > 1 { items.append(.button("Shut Down All")) }
        return items + [.button("Open Liberoxs Manager"), .button("Quit Liberoxs Manager")]
    }
    private var stoppable: [Profile] { profiles.filter { $0.state == .running && $0.mode != "terminal" && !stopping.contains($0.name) } }

    func act(_ action: String, _ p: Profile) {
        switch action {
        case "Open Desktop", "Show Desktop": desktop(p)
        case "Command Prompt": open(Program.usual[1], in: p)
        default: stop(p)
        }
    }
    func stopAll() { for p in stoppable { stop(p) } }
}

struct MenuBar: View {
    @ObservedObject var model: Model
    @Environment(\.openWindow) private var openWindow
    var body: some View {
        ForEach(Array(model.bar.enumerated()), id: \.offset) { _, item in
            switch item {
            case .header(let t): Text(t)
            case .divider: Divider()
            case .profile(let p, let label, let actions):
                Menu(label) { ForEach(actions, id: \.self) { a in Button(a) { model.act(a, p) } } }
            case .button(let t):
                Button(t) {
                    switch t {
                    case "Shut Down All": model.stopAll()
                    case "Open Liberoxs Manager": openWindow(id: "main"); NSApp.activate()
                    default: NSApp.terminate(nil)
                    }
                }
            }
        }
    }
}

/// The menu bar's icon; it keeps the list fresh while the window is closed or behind others
struct MenuBarLabel: View {
    @ObservedObject var model: Model
    var body: some View {
        let n = model.profiles.filter { $0.state == .running }.count
        Image(systemName: n > 0 ? "square.grid.2x2.fill" : "square.grid.2x2")
            .accessibilityLabel(n > 0 ? "Liberoxs: \(n) running" : "Liberoxs")
            .task {
                while !Task.isCancelled {
                    await model.refresh()
                    try? await Task.sleep(for: .seconds(5))
                }
            }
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
                    if let s = Tool.script, !Script.played { Script.played = true; Task { await Script.play(s, model) } }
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
        // what runs, at a glance, also with the window closed
        MenuBarExtra { MenuBar(model: model) } label: { MenuBarLabel(model: model) }
    }
}

final class Delegate: NSObject, NSApplicationDelegate {
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { false }   // it stays in the menu bar
}

@MainActor
enum Script {
    static var played = false       // the window can be closed and opened again
    static func play(_ script: String, _ model: Model) async {
        setvbuf(stdout, nil, _IOLBF, 0)
        while !model.loaded { try? await Task.sleep(for: .milliseconds(100)) }
        for one in script.components(separatedBy: ";") {
            let w = one.trimmingCharacters(in: .whitespaces).components(separatedBy: " "), rest = w.dropFirst().joined(separator: " ")
            // with no environment yet, only what needs none
            if model.current == nil && !["new", "wait", "print", "quit", "snapshot", "click", "menu"].contains(w[0]) && one.trimmingCharacters(in: .whitespaces) != "sheet new" { continue }
            let p = model.current ?? Profile("\tstopped\t\t0\t0\t1\t\t2\t2048\t64\t1\t1\t1")!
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
                for q in model.profiles { print("manager: \(q.name) \(q.state) \(q.mode) current \(q.current) \(q.cpus) cpus \(q.memory) MB disk \(q.size) network \(q.network) clipboard \(q.clipboard) writes \(q.writes) programs \(model.programs[q.name]?.count ?? -1) \(q.name == model.selected ? "*" : "")") }
                if let x = model.problem { print("manager: problem: \(x.title): \(x.text)"); model.problem = nil }
            case "menu":
                if rest == "Shut Down All" { model.stopAll(); break }
                if rest.isEmpty {
                    for item in model.bar {
                        switch item {
                        case .header(let t): print("manager: # \(t)")
                        case .divider: print("manager: --")
                        case .profile(_, let label, let actions): print("manager: \(label): \(actions.joined(separator: ", "))")
                        case .button(let t): print("manager: [\(t)]")
                        }
                    }
                    break
                }
                let to = rest.components(separatedBy: "/")
                let offered = model.bar.compactMap { if case .profile(let q, _, let a) = $0, to.count == 2, q.name == to[0], a.contains(to[1]) { return q } else { return nil } }
                if let q = offered.first { model.act(to[1], q) } else { print("manager: not in the menu: \(rest)") }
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
            case "close": NSApp.windows.first { $0.isVisible && $0.canBecomeMain }?.performClose(nil)
            case "quit":        // not with a sheet up: macOS would refuse
                model.sheet = nil
                model.removing = nil
                try? await Task.sleep(for: .seconds(1))
                NSApp.terminate(nil)
            default: print("manager: no command \(w[0])")
            }
        }
    }
}
