// swift-tools-version: 5.10
// SPDX-License-Identifier: GPL-3.0-only
// Native macOS SwiftUI packager front end for z8-extended.
// Build the .app bundle with ../build_macos_app.sh.

import PackageDescription

let package = Package(
    name: "Z8ExtendedPackager",
    platforms: [.macOS(.v14)],
    products: [
        .executable(name: "Z8ExtendedPackager", targets: ["Z8ExtendedPackager"]),
    ],
    targets: [
        .executableTarget(
            name: "Z8ExtendedPackager",
            path: "Sources/Z8ExtendedPackager"
        ),
    ]
)
