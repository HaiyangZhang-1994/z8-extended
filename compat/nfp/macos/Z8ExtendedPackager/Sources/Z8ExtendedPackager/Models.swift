// SPDX-License-Identifier: GPL-3.0-only
// Data models and streaming CryptoKit stock firmware validator for Z8 Extended Packager.

import CryptoKit
import Foundation

enum StockConstants {
    static let fileName = "Z_8_0311.bin"
    static let expectedBytes: Int64 = 99_051_117
    static let expectedSHA256 = "d67413c2ede6b9ce8887175f20700bd9fbad2a973a4820968c45503d15d80d96"
    static let defaultVersion = "04.71"
    static let defaultTag = "p2"
    static let upstreamCloneCommand = "git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git"
    static let modelsRepoURL = "https://github.com/YCX81/expeed7-models"
    static let homebrewLLVMCommand = "brew install llvm@21"
}

struct CardModelEntry: Identifiable {
    let id: String
    let filename: String
    let role: String
}

enum CardModelChecklist {
    static let entries: [CardModelEntry] = [
        CardModelEntry(id: "pcnnp744", filename: "PCNNP744.BIN", role: "Balanced (V4) Bird main detector"),
        CardModelEntry(id: "pcnnp74r", filename: "PCNNP74R.BIN", role: "Radar (High-Recall) Bird main detector"),
        CardModelEntry(id: "bird_c2", filename: "BIRD_C2.BIN", role: "Core 2 Bird local-zoom HD verifier (Photo)"),
        CardModelEntry(id: "m1u480", filename: "M1U480.BIN", role: "Core 2 Auto HD 480 full-frame detector (Photo, 30 Hz)"),
        CardModelEntry(id: "face_c2", filename: "FACE_C2.BIN", role: "Core 2 distant/RC1/crossing HD face zoom (Photo & Video People)"),
        CardModelEntry(id: "bodynp", filename: "BODYNP.BIN", role: "Body ReID continuity (Photo & Video People)"),
        CardModelEntry(id: "facenp", filename: "FACENP.BIN", role: "VIP Face Priority Re-ID (FACENP_V3_PCS16)"),
        CardModelEntry(id: "facea1a", filename: "FACEA1A.BIN", role: "VIP Face Priority dual-model verifier (FACEMDL_A1A)"),
        CardModelEntry(id: "land5", filename: "LAND5.BIN", role: "VIP Face Priority 5-point landmark aligner (LAND5MDL)"),
    ]
}

enum FirmwareProfile: String, CaseIterable, Identifiable {
    case full = "full"
    case coreNoLut = "core-no-lut"

    var id: String { rawValue }

    var displayName: String {
        switch self {
        case .full:
            return "Full (All Modules + 3D LUT)"
        case .coreNoLut:
            return "Core (No 3D LUT · 60fps)"
        }
    }

    var shortSubtitle: String {
        switch self {
        case .full:
            return "Live Photo + FilmSim/HDF + 3D LUT + C64 + Portrait + S&Q + Core 2 HD Sub-NPU (Photo & Video) + VIP Face Priority + ? Help"
        case .coreNoLut:
            return "High-framerate 60fps build without 3D LUT (frees 128 KiB ROM; keeps HDF/Grain + Core 2 HD Sub-NPU + VIP Face Priority)"
        }
    }
}

enum StockCheckState: Equatable {
    case empty
    case checking
    case valid(bytes: Int64, sha256: String)
    case invalid(reason: String)
}

struct ToolchainSnapshot: Decodable {
    struct PythonInfo: Decodable {
        let executable: String
        let version: String
        let packages: [String: Bool]
    }
    struct ClangInfo: Decodable {
        let found: Bool
        let path: String?
        let version: String?
    }
    struct LLVMBinInfo: Decodable {
        let found: Bool
        let dir: String?
        let tools: [String: String?]
        let missing: [String]
    }

    let platform: String
    let machine: String
    let python: PythonInfo
    let clang_21: ClangInfo
    let llvm_bin: LLVMBinInfo
    let default_cjk_font: String?
    let native_build_ready: Bool
    let container_fallbacks: [String: String]
    let hints: [String]
}

struct CatalogSnapshot: Decodable {
    struct AdapterInfo: Decodable {
        let upstream_name: String
        let upstream_repository: String
        let upstream_tag: String
        let upstream_commit: String
        let upstream_license: String
        let about_nfp_omitted: Bool
        let about_nfp_reason: String
    }
    struct UpstreamFeature: Decodable, Identifiable {
        let id: String
        let name: [String: String]?
        let summary: [String: String]?

        var displayTitle: String {
            let en = name?["en"] ?? id
            if let zh = name?["zh-Hans"], !zh.isEmpty {
                return "\(en) / \(zh)"
            }
            return en
        }
    }
    struct OmittedItem: Decodable, Identifiable {
        let id: String
        let name: String
        let reason: String
    }
    struct UpstreamInspection: Decodable {
        let path: String
        let detected_tag: String?
        let detected_commit: String?
        let adapter_expected_tag: String
        let tag_matches_adapter: Bool
        let feature_groups: [UpstreamFeature]
        let omitted_upstream_items: [OmittedItem]
    }

    let compat_nfp_adapter: AdapterInfo
    let upstream_nfp: UpstreamInspection?
}

/// Compute streaming SHA-256 and byte length of a local file off the main thread.
func computeFileSHA256(_ url: URL) -> (bytes: Int64, sha256: String)? {
    guard let handle = try? FileHandle(forReadingFrom: url) else {
        return nil
    }
    defer { try? handle.close() }

    var hasher = SHA256()
    var total: Int64 = 0
    while true {
        let chunk = try? handle.read(upToCount: 4 << 20)
        guard let data = chunk, !data.isEmpty else { break }
        hasher.update(data: data)
        total += Int64(data.count)
    }
    let hex = hasher.finalize().map { String(format: "%02x", $0) }.joined()
    return (total, hex)
}
