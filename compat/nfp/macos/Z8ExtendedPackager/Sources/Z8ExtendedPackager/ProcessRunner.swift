// SPDX-License-Identifier: GPL-3.0-only
// Subprocess execution, repository discovery, and Python/LLVM environment wiring.

import Foundation

enum RepoLocator {
    static func isValidRepoRoot(_ url: URL) -> Bool {
        let fm = FileManager.default
        return fm.fileExists(atPath: url.appendingPathComponent("build.py").path)
            && fm.fileExists(atPath: url.appendingPathComponent("compat/nfp/packager.py").path)
    }

    static func locateInitialRoot() -> URL? {
        let env = ProcessInfo.processInfo.environment
        if let raw = env["Z8_EXTENDED_ROOT"], !raw.isEmpty {
            let candidate = URL(fileURLWithPath: raw, isDirectory: true).standardizedFileURL
            if isValidRepoRoot(candidate) { return candidate }
        }
        if let plistPath = Bundle.main.object(forInfoDictionaryKey: "Z8ExtendedRepoPath") as? String,
           !plistPath.isEmpty {
            let candidate = URL(fileURLWithPath: plistPath, isDirectory: true).standardizedFileURL
            if isValidRepoRoot(candidate) { return candidate }
        }

        let rootsToWalk: [URL] = [
            URL(fileURLWithPath: FileManager.default.currentDirectoryPath, isDirectory: true),
            Bundle.main.bundleURL,
            URL(fileURLWithPath: CommandLine.arguments.first ?? ".").deletingLastPathComponent(),
        ]
        for start in rootsToWalk {
            var cursor = start.resolvingSymlinksInPath().standardizedFileURL
            for _ in 0..<10 {
                if isValidRepoRoot(cursor) {
                    return cursor
                }
                let parent = cursor.deletingLastPathComponent()
                if parent.path == cursor.path { break }
                cursor = parent
            }
        }
        return nil
    }
}

enum PythonLocator {
    static let preferredSearchPaths: [String] = [
        "/opt/homebrew/opt/llvm@21/bin",
        "/opt/homebrew/opt/llvm/bin",
        "/opt/homebrew/bin",
        "/usr/local/opt/llvm@21/bin",
        "/usr/local/opt/llvm/bin",
        "/usr/local/bin",
        "/usr/bin",
        "/bin",
        "/usr/sbin",
        "/sbin",
    ]

    static func locatePython3() -> String {
        let fm = FileManager.default
        if let override = ProcessInfo.processInfo.environment["Z8_EXTENDED_PYTHON"],
           fm.isExecutableFile(atPath: override) {
            return override
        }
        let candidates = [
            "/opt/homebrew/bin/python3",
            "/usr/local/bin/python3",
            "/usr/bin/python3",
        ]
        for path in candidates where fm.isExecutableFile(atPath: path) {
            return path
        }
        return "/usr/bin/env"
    }

    static func buildEnvironment() -> [String: String] {
        var env = ProcessInfo.processInfo.environment
        let existing = (env["PATH"] ?? "").split(separator: ":").map(String.init)
        var merged: [String] = []
        for entry in preferredSearchPaths + existing {
            if !entry.isEmpty && !merged.contains(entry) {
                merged.append(entry)
            }
        }
        env["PATH"] = merged.joined(separator: ":")
        env["LANG"] = "en_US.UTF-8"
        env["LC_ALL"] = "en_US.UTF-8"
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        return env
    }
}

struct CommandResult: Sendable {
    let exitCode: Int32
    let stdout: String
    let stderr: String

    func extractJSONData() -> Data? {
        guard let lo = stdout.firstIndex(of: "{"), let hi = stdout.lastIndex(of: "}") else {
            return nil
        }
        return Data(stdout[lo...hi].utf8)
    }
}

final class CommandRunner: @unchecked Sendable {
    private let lock = NSLock()
    private var activeProcess: Process?

    func cancel() {
        lock.lock()
        let proc = activeProcess
        lock.unlock()
        guard let proc, proc.isRunning else { return }
        proc.terminate()
        DispatchQueue.global().asyncAfter(deadline: .now() + 2.5) {
            if proc.isRunning {
                kill(proc.processIdentifier, SIGKILL)
            }
        }
    }

    func run(
        executable: String,
        arguments: [String],
        workingDirectory: URL? = nil,
        onLine: @escaping @Sendable (String) -> Void
    ) async throws -> CommandResult {
        let proc = Process()
        if executable == "/usr/bin/env" {
            proc.executableURL = URL(fileURLWithPath: "/usr/bin/env")
            proc.arguments = ["python3"] + arguments
        } else {
            proc.executableURL = URL(fileURLWithPath: executable)
            proc.arguments = arguments
        }
        proc.environment = PythonLocator.buildEnvironment()
        if let cwd = workingDirectory {
            proc.currentDirectoryURL = cwd
        }
        proc.standardInput = FileHandle.nullDevice

        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe

        let collector = LineCollector(onLine: onLine)

        return try await withCheckedThrowingContinuation { continuation in
            let group = DispatchGroup()

            for (pipe, isErr) in [(outPipe, false), (errPipe, true)] {
                group.enter()
                pipe.fileHandleForReading.readabilityHandler = { handle in
                    let data = handle.availableData
                    if data.isEmpty {
                        handle.readabilityHandler = nil
                        group.leave()
                    } else {
                        collector.append(data, isErr: isErr)
                    }
                }
            }

            group.enter()
            proc.terminationHandler = { _ in
                group.leave()
            }

            lock.lock()
            activeProcess = proc
            do {
                try proc.run()
                lock.unlock()
            } catch {
                activeProcess = nil
                lock.unlock()
                outPipe.fileHandleForReading.readabilityHandler = nil
                errPipe.fileHandleForReading.readabilityHandler = nil
                continuation.resume(throwing: error)
                return
            }

            group.notify(queue: .global()) { [weak self] in
                self?.lock.lock()
                self?.activeProcess = nil
                self?.lock.unlock()
                let result = collector.finish(exitCode: proc.terminationStatus)
                continuation.resume(returning: result)
            }
        }
    }
}

private final class LineCollector: @unchecked Sendable {
    private let lock = NSLock()
    private var stdoutData = Data()
    private var stderrData = Data()
    private var partialOut = Data()
    private var partialErr = Data()
    private let onLine: @Sendable (String) -> Void

    init(onLine: @escaping @Sendable (String) -> Void) {
        self.onLine = onLine
    }

    func append(_ data: Data, isErr: Bool) {
        var emitted: [String] = []
        lock.lock()
        if isErr {
            stderrData.append(data)
            partialErr.append(data)
            emitted = drainLines(&partialErr)
        } else {
            stdoutData.append(data)
            partialOut.append(data)
            emitted = drainLines(&partialOut)
        }
        lock.unlock()
        for line in emitted {
            onLine(line)
        }
    }

    func finish(exitCode: Int32) -> CommandResult {
        lock.lock()
        let tailOut = partialOut
        let tailErr = partialErr
        partialOut.removeAll()
        partialErr.removeAll()
        let outStr = String(decoding: stdoutData, as: UTF8.self)
        let errStr = String(decoding: stderrData, as: UTF8.self)
        lock.unlock()

        if !tailOut.isEmpty {
            onLine(String(decoding: tailOut, as: UTF8.self))
        }
        if !tailErr.isEmpty {
            onLine(String(decoding: tailErr, as: UTF8.self))
        }
        return CommandResult(exitCode: exitCode, stdout: outStr, stderr: errStr)
    }

    private func drainLines(_ buf: inout Data) -> [String] {
        var lines: [String] = []
        while let nl = buf.firstIndex(of: 0x0A) {
            let slice = buf[buf.startIndex..<nl]
            lines.append(String(decoding: slice, as: UTF8.self))
            buf = Data(buf[buf.index(after: nl)...])
        }
        return lines
    }
}
