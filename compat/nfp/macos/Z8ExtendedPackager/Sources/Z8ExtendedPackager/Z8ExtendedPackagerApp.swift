// SPDX-License-Identifier: GPL-3.0-only
// Application entry point and headless --self-test harness for Z8 Extended Packager.

import CryptoKit
import Foundation
import SwiftUI

@main
struct Z8ExtendedPackagerApp: App {
    @StateObject private var vm = PackagerViewModel()

    init() {
        if CommandLine.arguments.contains("--self-test") {
            Self.runHeadlessSelfTest()
        }
    }

    var body: some Scene {
        WindowGroup("Z8 Extended Packager") {
            ContentView(vm: vm)
        }
        .defaultSize(width: 1020, height: 740)
    }

    private static func runHeadlessSelfTest() -> Never {
        let sampleDigest = SHA256.hash(data: Data("z8-extended".utf8))
            .map { String(format: "%02x", $0) }
            .joined()
        let report: [String: Any] = [
            "status": "OK",
            "app": "Z8 Extended Packager",
            "bundle_id": Bundle.main.bundleIdentifier ?? "io.github.z8extended.packager",
            "python": PythonLocator.locatePython3(),
            "repo_detected": RepoLocator.locateInitialRoot() != nil,
            "stock_expected_bytes": StockConstants.expectedBytes,
            "default_identity": "\(StockConstants.defaultVersion).\(StockConstants.defaultTag)",
            "cryptokit_check": sampleDigest.count == 64,
        ]
        if let json = try? JSONSerialization.data(withJSONObject: report, options: [.prettyPrinted, .sortedKeys]),
           let text = String(data: json, encoding: .utf8) {
            print(text)
        }
        exit(0)
    }
}
