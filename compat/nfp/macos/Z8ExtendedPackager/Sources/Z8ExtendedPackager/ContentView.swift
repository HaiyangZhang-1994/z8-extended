// SPDX-License-Identifier: GPL-3.0-only
// Native macOS SwiftUI interface for Z8 Extended Packager.

import AppKit
import SwiftUI
import UniformTypeIdentifiers

struct ContentView: View {
    @ObservedObject var vm: PackagerViewModel
    @State private var isDropTargeted = false
    @State private var showModelsChecklist = false
    @State private var showAttachSection = false

    var body: some View {
        HSplitView {
            leftConfigPane
                .frame(minWidth: 430, idealWidth: 480)
            rightStatusAndLogPane
                .frame(minWidth: 440, idealWidth: 520)
        }
        .frame(minWidth: 920, minHeight: 680)
        .onAppear {
            vm.refreshEnvironment()
        }
    }

    // MARK: - Left Configuration Pane

    private var leftConfigPane: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 14) {
                headerBanner
                repoLocationCard
                stockFirmwareCard
                profileAndOptionsCard
                upstreamNfpCard
                modelsChecklistCard
                attachBridgeCard
            }
            .padding(16)
        }
        .background(Color(nsColor: .windowBackgroundColor))
    }

    private var headerBanner: some View {
        HStack(spacing: 12) {
            Image(systemName: "camera.aperture")
                .font(.system(size: 30, weight: .semibold))
                .foregroundStyle(.tint)
            VStack(alignment: .leading, spacing: 2) {
                Text("Z8 Extended Packager")
                    .font(.title2.bold())
                Text("Modular Pure-EL1 Firmware Builder for Nikon Z8 (C 3.11 -> C 4.71) · GPL-3.0-only Non-Fork Bridge")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
            Spacer()
        }
    }

    private var repoLocationCard: some View {
        GroupBox("z8-extended Repository") {
            VStack(alignment: .leading, spacing: 8) {
                HStack {
                    TextField("Path to z8-extended checkout", text: $vm.repoRootPath)
                        .textFieldStyle(.roundedBorder)
                    Button("Browse…") {
                        if let url = pickDirectory(title: "Select z8-extended repository") {
                            vm.repoRootPath = url.path
                            vm.refreshEnvironment()
                        }
                    }
                }
                if vm.repoRootURL == nil {
                    Label("Directory must contain build.py and compat/nfp/packager.py", systemImage: "exclamationmark.triangle.fill")
                        .font(.caption)
                        .foregroundStyle(.orange)
                }
            }
            .padding(6)
        }
    }

    private var stockFirmwareCard: some View {
        GroupBox("1. Official Stock Firmware (Z_8_0311.bin)") {
            VStack(alignment: .leading, spacing: 10) {
                ZStack {
                    RoundedRectangle(cornerRadius: 10)
                        .strokeBorder(
                            isDropTargeted ? Color.accentColor : Color.secondary.opacity(0.35),
                            style: StrokeStyle(lineWidth: isDropTargeted ? 2 : 1, dash: [6, 4])
                        )
                        .background(
                            RoundedRectangle(cornerRadius: 10)
                                .fill(isDropTargeted ? Color.accentColor.opacity(0.08) : Color.secondary.opacity(0.04))
                        )
                    VStack(spacing: 6) {
                        Image(systemName: "arrow.down.doc")
                            .font(.title2)
                            .foregroundStyle(.secondary)
                        Text(vm.stockPath.isEmpty ? "Drag & Drop Z_8_0311.bin Here" : URL(fileURLWithPath: vm.stockPath).lastPathComponent)
                            .font(.headline)
                        Text("Official Nikon Z8 C 3.11 (99,051,117 bytes) · Verified locally via SHA-256")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    .padding(.vertical, 14)
                }
                .onDrop(of: [.fileURL], isTargeted: $isDropTargeted) { providers in
                    handleStockDrop(providers)
                }

                HStack {
                    TextField("Path to Z_8_0311.bin", text: $vm.stockPath)
                        .textFieldStyle(.roundedBorder)
                        .onSubmit {
                            if !vm.stockPath.isEmpty {
                                vm.setStockFile(URL(fileURLWithPath: vm.stockPath))
                            }
                        }
                    Button("Browse…") {
                        if let url = pickFile(title: "Select official Nikon Z8 C 3.11 Z_8_0311.bin", allowedExtensions: ["bin"]) {
                            vm.setStockFile(url)
                        }
                    }
                }

                stockStatusBadge
            }
            .padding(6)
        }
    }

    @ViewBuilder
    private var stockStatusBadge: some View {
        switch vm.stockState {
        case .empty:
            Label("No stock firmware selected yet.", systemImage: "info.circle")
                .font(.caption)
                .foregroundStyle(.secondary)
        case .checking:
            HStack(spacing: 6) {
                ProgressView().controlSize(.small)
                Text("Verifying SHA-256…")
                    .font(.caption)
            }
        case .valid(_, let sha):
            VStack(alignment: .leading, spacing: 2) {
                Label("Verified Official Nikon Z8 C 3.11", systemImage: "checkmark.seal.fill")
                    .font(.caption.bold())
                    .foregroundStyle(.green)
                Text("SHA-256: \(sha)")
                    .font(.system(.caption2, design: .monospaced))
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
            }
        case .invalid(let reason):
            Label(reason, systemImage: "xmark.octagon.fill")
                .font(.caption)
                .foregroundStyle(.red)
        }
    }

    private var profileAndOptionsCard: some View {
        GroupBox("2. z8-extended Profile & Options") {
            VStack(alignment: .leading, spacing: 10) {
                Picker("Profile", selection: $vm.profile) {
                    ForEach(FirmwareProfile.allCases) { p in
                        Text(p.displayName).tag(p)
                    }
                }
                .pickerStyle(.segmented)

                Text(vm.profile.shortSubtitle)
                    .font(.caption)
                    .foregroundStyle(.secondary)

                Divider()

                Toggle(isOn: $vm.enableUsbDiag) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("Read-only USB Diagnostics (--enable usb-diag)")
                            .font(.subheadline.weight(.medium))
                        Text("Default OFF (zero USB ROM hooks). Strictly read-only PTP 0x95E0..0x95E3 when opted in.")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                }

                Toggle(isOn: $vm.includeCjkFont) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("Include Stage 3 CJK Font Overlay")
                            .font(.subheadline.weight(.medium))
                        Text("Uncheck to pass --skip-fontzh (English menus only; Stage 3 CJK covers all 91 multi-line ? Help items).")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                }

                if vm.includeCjkFont {
                    HStack {
                        TextField("Optional custom .ttc / .ttf font (auto-detected if empty)", text: $vm.customFontPath)
                            .textFieldStyle(.roundedBorder)
                        Button("Font…") {
                            if let url = pickFile(title: "Select CJK TrueType font", allowedExtensions: ["ttc", "ttf", "otf"]) {
                                vm.customFontPath = url.path
                            }
                        }
                    }
                }

                Divider()

                HStack(spacing: 12) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("Version (NN.NN)")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        TextField("04.71", text: $vm.version)
                            .textFieldStyle(.roundedBorder)
                            .frame(width: 90)
                    }
                    VStack(alignment: .leading, spacing: 2) {
                        Text("Tag ([a-z][0-9])")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        TextField("p3", text: $vm.tag)
                            .textFieldStyle(.roundedBorder)
                            .frame(width: 70)
                    }
                    VStack(alignment: .leading, spacing: 2) {
                        Text("Output (.bin or folder)")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        HStack {
                            TextField("Output path", text: $vm.outputPath)
                                .textFieldStyle(.roundedBorder)
                            Button("Choose…") {
                                if let url = pickSaveFile(defaultName: vm.expectedPackageFileName) {
                                    vm.outputPath = url.path
                                }
                            }
                        }
                    }
                }
            }
            .padding(6)
        }
    }

    private var upstreamNfpCard: some View {
        let adapterTag = vm.catalog?.compat_nfp_adapter.upstream_tag ?? "latest"
        return GroupBox("3. Optional External Upstream NikonFirmwarePatch (Non-Fork)") {
            VStack(alignment: .leading, spacing: 10) {
                Toggle(isOn: $vm.enableUpstreamNfp) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("Compose with External Upstream NFP (\(adapterTag))")
                            .font(.subheadline.weight(.medium))
                        Text("Reads your own unmodified XinmiaoZhao/NikonFirmwarePatch checkout (GPL-3.0-only). Zero upstream files are vendored in z8-extended.")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                }
                .onChange(of: vm.enableUpstreamNfp) { _, _ in
                    vm.refreshEnvironment()
                }

                if vm.enableUpstreamNfp {
                    HStack {
                        TextField("Path to local NikonFirmwarePatch checkout", text: $vm.upstreamNfpPath)
                            .textFieldStyle(.roundedBorder)
                        Button("Browse…") {
                            if let url = pickDirectory(title: "Select local XinmiaoZhao/NikonFirmwarePatch checkout") {
                                vm.upstreamNfpPath = url.path
                                vm.refreshEnvironment()
                            }
                        }
                    }

                    HStack(spacing: 8) {
                        Button("Copy git clone command") {
                            vm.copyToPasteboard(StockConstants.upstreamCloneCommand, notice: "Copied upstream git clone command.")
                        }
                        .controlSize(.small)

                        Button("Inspect Checkout") {
                            vm.refreshEnvironment()
                        }
                        .controlSize(.small)
                    }

                    if let unfp = vm.catalog?.upstream_nfp {
                        VStack(alignment: .leading, spacing: 4) {
                            Label(
                                "Detected \(unfp.feature_groups.count) NFP feature groups (tag: \(unfp.detected_tag ?? "untagged"))",
                                systemImage: "checkmark.circle.fill"
                            )
                            .font(.caption.bold())
                            .foregroundStyle(.green)

                            ForEach(unfp.feature_groups) { fg in
                                Text("• \(fg.id) — \(fg.displayTitle)")
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                            }
                            ForEach(unfp.omitted_upstream_items) { om in
                                Label("\(om.name) cleanly omitted (Setup Menu Row 0 compatibility)", systemImage: "minus.circle")
                                    .font(.caption)
                                    .foregroundStyle(.orange)
                            }
                            Label("0x40B0E000..0x40B10000 NFP Log workspace 100% protected (+118.75 KiB 9-bank layout)", systemImage: "shield.checkered")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                        .padding(8)
                        .background(Color.secondary.opacity(0.06), in: RoundedRectangle(cornerRadius: 8))
                    }
                }
            }
            .padding(6)
        }
    }

    private var modelsChecklistCard: some View {
        GroupBox {
            DisclosureGroup("4. Card FWEXT/ AI Models Checklist (Optional · expeed7-models)", isExpanded: $showModelsChecklist) {
                VStack(alignment: .leading, spacing: 6) {
                    Text("Core 2 HD Sub-NPU defaults to On (Auto) in AI AF Optimization (Row 7) with Bird Main Model (Row 8). Copy open-weight .BIN models from YCX81/expeed7-models into FWEXT/ on your card:")
                        .font(.caption)
                        .foregroundStyle(.secondary)

                    ForEach(CardModelChecklist.entries) { item in
                        HStack(alignment: .firstTextBaseline, spacing: 6) {
                            Text(item.filename)
                                .font(.system(.caption, design: .monospaced).bold())
                                .frame(width: 108, alignment: .leading)
                            Text(item.role)
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                    }

                    HStack(spacing: 8) {
                        Button("Copy expeed7-models URL") {
                            vm.copyToPasteboard(StockConstants.modelsRepoURL, notice: "Copied YCX81/expeed7-models URL.")
                        }
                        .controlSize(.small)
                    }
                    .padding(.top, 2)
                }
                .padding(.top, 8)
            }
            .padding(4)
        }
    }

    private var attachBridgeCard: some View {
        GroupBox {
            DisclosureGroup("Attach Bridge to Upstream NFP Mac App (Non-Fork)", isExpanded: $showAttachSection) {
                VStack(alignment: .leading, spacing: 8) {
                    Text("Creates a bridged COPY of your external Z8 Patch Builder.app without modifying upstream git or the original app bundle.")
                        .font(.caption)
                        .foregroundStyle(.secondary)

                    HStack {
                        TextField("Path to upstream Z8 Patch Builder.app", text: $vm.upstreamNfpAppPath)
                            .textFieldStyle(.roundedBorder)
                        Button("Pick .app…") {
                            if let url = pickAppBundle() {
                                vm.upstreamNfpAppPath = url.path
                            }
                        }
                    }

                    HStack {
                        TextField("Output folder for bridged copy", text: $vm.bridgedAppOutputDir)
                            .textFieldStyle(.roundedBorder)
                        Button("Folder…") {
                            if let url = pickDirectory(title: "Choose output folder for bridged app copy") {
                                vm.bridgedAppOutputDir = url.path
                            }
                        }
                    }

                    Toggle("Allow 4-group audited NFP superset if subset selected in upstream app", isOn: $vm.allowNfpSuperset)
                        .font(.caption)

                    Button("Create Bridged Copy…") {
                        vm.attachToUpstreamNfpApp()
                    }
                    .disabled(vm.isRunning || vm.upstreamNfpAppPath.isEmpty || vm.bridgedAppOutputDir.isEmpty)
                }
                .padding(.top, 8)
            }
            .padding(4)
        }
    }

    // MARK: - Right Toolchain & Build Log Pane

    private var rightStatusAndLogPane: some View {
        VStack(alignment: .leading, spacing: 12) {
            toolchainCard
            actionBar
            if let msg = vm.statusMessage {
                HStack(spacing: 8) {
                    Image(systemName: vm.statusIsError ? "exclamationmark.triangle.fill" : "info.circle.fill")
                        .foregroundStyle(vm.statusIsError ? .red : .blue)
                    Text(msg)
                        .font(.callout)
                        .textSelection(.enabled)
                    Spacer()
                }
                .padding(10)
                .background(
                    (vm.statusIsError ? Color.red : Color.blue).opacity(0.08),
                    in: RoundedRectangle(cornerRadius: 8)
                )
            }
            buildLogCard
        }
        .padding(16)
    }

    private var toolchainCard: some View {
        GroupBox {
            VStack(alignment: .leading, spacing: 8) {
                HStack {
                    Label("Local Toolchain Check", systemImage: "wrench.and.screwdriver")
                        .font(.headline)
                    Spacer()
                    if let tc = vm.toolchain {
                        Text(tc.native_build_ready ? "Native Build Ready" : "Dry-Run Only (Missing Tools)")
                            .font(.caption.bold())
                            .padding(.horizontal, 8)
                            .padding(.vertical, 3)
                            .background(
                                (tc.native_build_ready ? Color.green : Color.orange).opacity(0.16),
                                in: Capsule()
                            )
                            .foregroundStyle(tc.native_build_ready ? .green : .orange)
                    }
                    Button("Re-check") {
                        vm.refreshEnvironment()
                    }
                    .controlSize(.small)
                }

                if let tc = vm.toolchain {
                    VStack(alignment: .leading, spacing: 4) {
                        toolchainRow(
                            ok: true,
                            label: "Python \(tc.python.version)",
                            detail: tc.python.executable
                        )
                        toolchainRow(
                            ok: tc.clang_21.found,
                            label: "Clang 21",
                            detail: tc.clang_21.version ?? "Not found (install brew install llvm@21)"
                        )
                        toolchainRow(
                            ok: tc.llvm_bin.found,
                            label: "LLVM Tools (ld.lld, llvm-objcopy, llvm-nm)",
                            detail: tc.llvm_bin.found
                                ? (tc.llvm_bin.dir ?? "Found on PATH")
                                : "Missing: \(tc.llvm_bin.missing.joined(separator: ", "))"
                        )
                        let pyOk = (tc.python.packages["keystone"] ?? false) && (tc.python.packages["capstone"] ?? false)
                        let pilOk = tc.python.packages["PIL"] ?? false
                        toolchainRow(
                            ok: pyOk,
                            label: "Python Packages",
                            detail: "keystone=\(tc.python.packages["keystone"] == true ? "ok" : "missing"), capstone=\(tc.python.packages["capstone"] == true ? "ok" : "missing"), Pillow=\(pilOk ? "ok" : "optional/--skip-fontzh")"
                        )
                        if !tc.container_fallbacks.isEmpty {
                            toolchainRow(
                                ok: true,
                                label: "Container Fallback",
                                detail: tc.container_fallbacks.keys.sorted().joined(separator: ", ")
                            )
                        }
                    }

                    if !tc.native_build_ready {
                        HStack(spacing: 8) {
                            Text("macOS native setup: `brew install llvm@21 && pip3 install -r requirements.txt`")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                            Spacer()
                            Button("Copy brew cmd") {
                                vm.copyToPasteboard(StockConstants.homebrewLLVMCommand, notice: "Copied: brew install llvm@21")
                            }
                            .controlSize(.small)
                        }
                    }
                } else {
                    HStack(spacing: 8) {
                        ProgressView().controlSize(.small)
                        Text("Inspecting local Python & LLVM toolchain…")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                }
            }
            .padding(6)
        }
    }

    private func toolchainRow(ok: Bool, label: String, detail: String) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 6) {
            Image(systemName: ok ? "checkmark.circle.fill" : "exclamationmark.circle.fill")
                .foregroundStyle(ok ? .green : .orange)
                .font(.caption)
            Text(label + ":")
                .font(.caption.bold())
            Text(detail)
                .font(.system(.caption, design: .monospaced))
                .foregroundStyle(.secondary)
                .lineLimit(1)
                .truncationMode(.middle)
        }
    }

    private var actionBar: some View {
        HStack(spacing: 10) {
            Button {
                vm.runDryRun()
            } label: {
                Label("Dry Run Plan", systemImage: "checklist")
            }
            .disabled(vm.isRunning || vm.repoRootURL == nil)

            Button {
                vm.runBuild()
            } label: {
                Label("Build Firmware", systemImage: "hammer.fill")
            }
            .buttonStyle(.borderedProminent)
            .disabled(vm.isRunning || vm.repoRootURL == nil)

            Button {
                if let url = pickFile(title: "Select Nikon Z8 .bin package to verify", allowedExtensions: ["bin"]) {
                    vm.runVerify(packageURL: url)
                }
            } label: {
                Label("Verify .bin…", systemImage: "checkmark.shield")
            }
            .disabled(vm.isRunning || vm.repoRootURL == nil)

            if vm.isRunning {
                Button(role: .destructive) {
                    vm.cancelActiveTask()
                } label: {
                    Label("Cancel", systemImage: "stop.circle")
                }
            }

            Spacer()

            if let out = vm.lastOutputURL {
                Button {
                    NSWorkspace.shared.activateFileViewerSelecting([out])
                } label: {
                    Label("Reveal in Finder", systemImage: "folder")
                }
            }
        }
    }

    private var buildLogCard: some View {
        GroupBox {
            VStack(alignment: .leading, spacing: 6) {
                HStack {
                    Label("Build & Verification Log", systemImage: "terminal")
                        .font(.headline)
                    if vm.isRunning {
                        ProgressView().controlSize(.small)
                    }
                    Spacer()
                    Button("Copy Log") {
                        vm.copyToPasteboard(vm.logLines.joined(separator: "\n"), notice: "Copied log to clipboard.")
                    }
                    .controlSize(.small)
                    .disabled(vm.logLines.isEmpty)
                    Button("Clear") {
                        vm.clearLog()
                    }
                    .controlSize(.small)
                    .disabled(vm.logLines.isEmpty)
                }

                ScrollViewReader { proxy in
                    ScrollView {
                        LazyVStack(alignment: .leading, spacing: 2) {
                            if vm.logLines.isEmpty {
                                Text("Ready. Drop Z_8_0311.bin and click \"Dry Run Plan\" or \"Build Firmware\".")
                                    .font(.system(.caption, design: .monospaced))
                                    .foregroundStyle(.secondary)
                                    .padding(6)
                            } else {
                                ForEach(Array(vm.logLines.enumerated()), id: \.offset) { idx, line in
                                    Text(line)
                                        .font(.system(.caption, design: .monospaced))
                                        .frame(maxWidth: .infinity, alignment: .leading)
                                        .textSelection(.enabled)
                                        .id(idx)
                                }
                            }
                        }
                        .padding(8)
                    }
                    .background(Color(nsColor: .textBackgroundColor), in: RoundedRectangle(cornerRadius: 6))
                    .onChange(of: vm.logLines.count) { _, newCount in
                        if newCount > 0 {
                            proxy.scrollTo(newCount - 1, anchor: .bottom)
                        }
                    }
                }
            }
            .padding(4)
        }
    }

    // MARK: - File Pickers & Drag-and-Drop

    private func handleStockDrop(_ providers: [NSItemProvider]) -> Bool {
        guard let provider = providers.first(where: { $0.hasItemConformingToTypeIdentifier(UTType.fileURL.identifier) }) else {
            return false
        }
        provider.loadItem(forTypeIdentifier: UTType.fileURL.identifier, options: nil) { item, _ in
            let url: URL?
            if let data = item as? Data {
                url = URL(dataRepresentation: data, relativeTo: nil)
            } else {
                url = item as? URL
            }
            if let url {
                Task { @MainActor in
                    vm.setStockFile(url)
                }
            }
        }
        return true
    }

    private func pickFile(title: String, allowedExtensions: [String]) -> URL? {
        let panel = NSOpenPanel()
        panel.title = title
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.allowedContentTypes = allowedExtensions.compactMap { UTType(filenameExtension: $0) }
        return panel.runModal() == .OK ? panel.url : nil
    }

    private func pickAppBundle() -> URL? {
        let panel = NSOpenPanel()
        panel.title = "Select upstream NikonFirmwarePatch macOS App (.app)"
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.allowedContentTypes = [.applicationBundle]
        return panel.runModal() == .OK ? panel.url : nil
    }

    private func pickDirectory(title: String) -> URL? {
        let panel = NSOpenPanel()
        panel.title = title
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = false
        return panel.runModal() == .OK ? panel.url : nil
    }

    private func pickSaveFile(defaultName: String) -> URL? {
        let panel = NSSavePanel()
        panel.title = "Choose output firmware .bin path"
        panel.nameFieldStringValue = defaultName
        panel.canCreateDirectories = true
        return panel.runModal() == .OK ? panel.url : nil
    }
}
