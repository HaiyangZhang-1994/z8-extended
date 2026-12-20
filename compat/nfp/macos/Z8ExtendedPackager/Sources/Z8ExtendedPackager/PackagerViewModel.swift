// SPDX-License-Identifier: GPL-3.0-only
// MainActor view model driving Z8 Extended Packager UI and packager.py subprocesses.

import AppKit
import Foundation
import SwiftUI

@MainActor
final class PackagerViewModel: ObservableObject {
    @Published var repoRootPath: String = ""
    @Published var stockPath: String = ""
    @Published var stockState: StockCheckState = .empty

    @Published var profile: FirmwareProfile = .full
    @Published var enableUsbDiag: Bool = false
    @Published var includeCjkFont: Bool = true
    @Published var customFontPath: String = ""
    @Published var version: String = StockConstants.defaultVersion
    @Published var tag: String = StockConstants.defaultTag
    @Published var outputPath: String = ""

    @Published var enableUpstreamNfp: Bool = false
    @Published var upstreamNfpPath: String = ""

    // Optional non-fork "Attach to Upstream NFP Mac App" fields
    @Published var upstreamNfpAppPath: String = ""
    @Published var bridgedAppOutputDir: String = ""
    @Published var allowNfpSuperset: Bool = false

    @Published var toolchain: ToolchainSnapshot?
    @Published var catalog: CatalogSnapshot?
    @Published var logLines: [String] = []
    @Published var isRunning: Bool = false
    @Published var statusMessage: String?
    @Published var statusIsError: Bool = false
    @Published var lastOutputURL: URL?

    private let runner = CommandRunner()

    init() {
        if let detected = RepoLocator.locateInitialRoot() {
            repoRootPath = detected.path
            outputPath = detected
                .appendingPathComponent("out", isDirectory: true)
                .appendingPathComponent("Z_8_0471.bin")
                .path
            bridgedAppOutputDir = detected
                .appendingPathComponent("out/macos-bridged", isDirectory: true)
                .path
        } else {
            let desktop = FileManager.default.urls(for: .desktopDirectory, in: .userDomainMask).first
                ?? FileManager.default.homeDirectoryForCurrentUser
            outputPath = desktop.appendingPathComponent("Z_8_0471.bin").path
            bridgedAppOutputDir = desktop.appendingPathComponent("z8-extended-bridged-app").path
        }
    }

    var repoRootURL: URL? {
        guard !repoRootPath.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return nil }
        let url = URL(fileURLWithPath: repoRootPath, isDirectory: true)
        return RepoLocator.isValidRepoRoot(url) ? url : nil
    }

    var expectedPackageFileName: String {
        let cleaned = version.replacingOccurrences(of: ".", with: "")
        return cleaned.count == 4 ? "Z_8_\(cleaned).bin" : "Z_8_0471.bin"
    }

    func appendLog(_ line: String) {
        logLines.append(line)
        if logLines.count > 4000 {
            logLines.removeFirst(logLines.count - 4000)
        }
    }

    func clearLog() {
        logLines.removeAll()
    }

    func copyToPasteboard(_ text: String, notice: String) {
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setString(text, forType: .string)
        statusMessage = notice
        statusIsError = false
    }

    func setStockFile(_ url: URL) {
        stockPath = url.path
        stockState = .checking
        let target = url
        Task.detached(priority: .userInitiated) {
            let digest = computeFileSHA256(target)
            await MainActor.run { [weak self] in
                guard let self, self.stockPath == target.path else { return }
                guard let digest else {
                    self.stockState = .invalid(reason: "Unable to read file")
                    return
                }
                if digest.bytes != StockConstants.expectedBytes {
                    self.stockState = .invalid(
                        reason: "Size mismatch: \(digest.bytes) B (expected \(StockConstants.expectedBytes) B)"
                    )
                } else if digest.sha256 != StockConstants.expectedSHA256 {
                    self.stockState = .invalid(
                        reason: "SHA-256 mismatch (not official Nikon Z8 C 3.11 Z_8_0311.bin)"
                    )
                } else {
                    self.stockState = .valid(bytes: digest.bytes, sha256: digest.sha256)
                }
            }
        }
    }

    func refreshEnvironment() {
        guard let root = repoRootURL else {
            statusMessage = "Select a valid z8-extended repository folder (containing build.py)"
            statusIsError = true
            return
        }
        let packager = root.appendingPathComponent("compat/nfp/packager.py").path
        let py = PythonLocator.locatePython3()
        let nfpDir = enableUpstreamNfp && !upstreamNfpPath.isEmpty ? upstreamNfpPath : nil

        Task {
            do {
                let probeRes = try await runner.run(
                    executable: py,
                    arguments: ["-B", packager, "--probe-toolchain"],
                    workingDirectory: root,
                    onLine: { _ in }
                )
                if probeRes.exitCode == 0, let data = probeRes.extractJSONData() {
                    let parsed = try JSONDecoder().decode(ToolchainSnapshot.self, from: data)
                    self.toolchain = parsed
                }

                var catArgs = ["-B", packager, "--catalog-json"]
                if let nfpDir {
                    catArgs += ["--with-nfp", nfpDir]
                }
                let catRes = try await runner.run(
                    executable: py,
                    arguments: catArgs,
                    workingDirectory: root,
                    onLine: { _ in }
                )
                if catRes.exitCode == 0, let data = catRes.extractJSONData() {
                    let parsed = try JSONDecoder().decode(CatalogSnapshot.self, from: data)
                    self.catalog = parsed
                    self.statusMessage = nil
                    self.statusIsError = false
                } else if let nfpDir {
                    self.statusMessage = "Upstream NFP check failed for \(nfpDir): \(catRes.stderr.trimmingCharacters(in: .whitespacesAndNewlines))"
                    self.statusIsError = true
                }
            } catch {
                self.statusMessage = "Environment check error: \(error.localizedDescription)"
                self.statusIsError = true
            }
        }
    }

    private func buildPackagerArgs(dryRun: Bool) -> [String]? {
        guard let root = repoRootURL else {
            statusMessage = "Select a valid z8-extended repository folder first."
            statusIsError = true
            return nil
        }
        var args = [
            "-B",
            root.appendingPathComponent("compat/nfp/packager.py").path,
            "--patch",
            "--profile", profile.rawValue,
            "--version", version.trimmingCharacters(in: .whitespacesAndNewlines),
            "--tag", tag.trimmingCharacters(in: .whitespacesAndNewlines),
        ]
        if !stockPath.isEmpty {
            args += ["--stock", stockPath]
        }
        if !outputPath.isEmpty {
            args += ["--output", outputPath]
        }
        if enableUsbDiag {
            args += ["--enable", "usb-diag"]
        }
        if !includeCjkFont {
            args.append("--skip-fontzh")
        } else if !customFontPath.isEmpty {
            args += ["--font", customFontPath]
        }
        if enableUpstreamNfp {
            guard !upstreamNfpPath.isEmpty else {
                statusMessage = "Choose your local unmodified NikonFirmwarePatch checkout folder (or turn off NFP integration)."
                statusIsError = true
                return nil
            }
            args += ["--with-nfp", upstreamNfpPath]
        }
        if dryRun {
            args.append("--dry-run")
        }
        return args
    }

    func runDryRun() {
        guard !isRunning, let root = repoRootURL, let args = buildPackagerArgs(dryRun: true) else { return }
        runSubprocess(
            title: "Dry-Run Build Plan",
            executable: PythonLocator.locatePython3(),
            arguments: args,
            workingDirectory: root,
            successMessage: "Dry-run plan validated cleanly (0 ROM bank collisions, NFP Log guard intact)."
        )
    }

    func runBuild() {
        guard !isRunning, let root = repoRootURL else { return }
        guard case .valid = stockState else {
            statusMessage = "Drop or browse an official Nikon Z8 C 3.11 Z_8_0311.bin first."
            statusIsError = true
            return
        }
        guard !outputPath.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
            statusMessage = "Choose an output .bin path or folder."
            statusIsError = true
            return
        }
        guard let args = buildPackagerArgs(dryRun: false) else { return }
        let outURL = URL(fileURLWithPath: outputPath)
        runSubprocess(
            title: "Build z8-extended Firmware",
            executable: PythonLocator.locatePython3(),
            arguments: args,
            workingDirectory: root,
            successMessage: "Firmware built and verified: \(outURL.lastPathComponent)",
            onSuccessURL: outURL
        )
    }

    func runVerify(packageURL: URL) {
        guard !isRunning, let root = repoRootURL else { return }
        let args = [
            "-B",
            root.appendingPathComponent("compat/nfp/packager.py").path,
            "--verify", packageURL.path,
        ]
        runSubprocess(
            title: "Verify Package (\(packageURL.lastPathComponent))",
            executable: PythonLocator.locatePython3(),
            arguments: args,
            workingDirectory: root,
            successMessage: "Package verification PASSED: \(packageURL.lastPathComponent)"
        )
    }

    func attachToUpstreamNfpApp() {
        guard !isRunning, let root = repoRootURL else { return }
        guard !upstreamNfpAppPath.isEmpty, !bridgedAppOutputDir.isEmpty else {
            statusMessage = "Select both an existing upstream Z8 Patch Builder.app and a destination folder."
            statusIsError = true
            return
        }
        var args = [
            "-B",
            root.appendingPathComponent("compat/nfp/macos/nfp_app_bridge.py").path,
            "--attach-nfp-app", upstreamNfpAppPath,
            "--out", bridgedAppOutputDir,
            "--z8-extended-root", root.path,
            "--profile", profile.rawValue,
            "--force",
        ]
        if !upstreamNfpPath.isEmpty {
            args += ["--upstream-nfp", upstreamNfpPath]
        }
        if enableUsbDiag {
            args += ["--enable", "usb-diag"]
        }
        if !includeCjkFont {
            args.append("--skip-fontzh")
        }
        if allowNfpSuperset {
            args.append("--allow-nfp-superset")
        }
        runSubprocess(
            title: "Attach Non-Fork Bridge to Upstream NFP Mac App",
            executable: PythonLocator.locatePython3(),
            arguments: args,
            workingDirectory: root,
            successMessage: "Created bridged app copy in \(bridgedAppOutputDir) (original app untouched).",
            onSuccessURL: URL(fileURLWithPath: bridgedAppOutputDir, isDirectory: true)
        )
    }

    func cancelActiveTask() {
        runner.cancel()
        appendLog("[cancelled by user]")
    }

    private func runSubprocess(
        title: String,
        executable: String,
        arguments: [String],
        workingDirectory: URL,
        successMessage: String,
        onSuccessURL: URL? = nil
    ) {
        isRunning = true
        statusMessage = "Running: \(title)…"
        statusIsError = false
        appendLog("=== \(title) ===")
        appendLog("$ \(executable) \(arguments.joined(separator: " "))")

        Task {
            do {
                let res = try await runner.run(
                    executable: executable,
                    arguments: arguments,
                    workingDirectory: workingDirectory,
                    onLine: { [weak self] line in
                        Task { @MainActor in
                            self?.appendLog(line)
                        }
                    }
                )
                self.isRunning = false
                if res.exitCode == 0 {
                    self.statusMessage = successMessage
                    self.statusIsError = false
                    if let url = onSuccessURL {
                        self.lastOutputURL = url
                    }
                } else {
                    self.statusMessage = "\(title) failed (exit \(res.exitCode)). See build log."
                    self.statusIsError = true
                }
            } catch {
                self.isRunning = false
                self.appendLog("ERROR: \(error.localizedDescription)")
                self.statusMessage = error.localizedDescription
                self.statusIsError = true
            }
        }
    }
}
