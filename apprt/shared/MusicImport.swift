import AVFoundation
import CoreMedia
import Foundation
import ImageIO

/// A host audio file prepared for the guest music library.
private struct PreparedTrack {
    let url: URL
    let title: String
    let artist: String
    let album: String
    let albumArtist: String
    let genre: String
    let year: Int32
    let track: Int32
    let trackCount: Int32
    let disc: Int32
    let discCount: Int32
    let durationMs: Int32
    let artworkURL: URL?
    let audioFormat: Int32
    let sampleRate: Int32
    let bitRate: Int32
    let durationFrames: Int64
    let gaplessHeuristic: Int32
    let gaplessDelay: Int32
    let gaplessDrain: Int32
    let gaplessResynch: Int32
}

/// Settings > Import Music (ui/Sources/Pages.swift) on the real Mac and iPhone apps: reads audio metadata with
/// AVFoundation, converts anything that is not MP3 or M4A to M4A, and hands the files to native/kern/musicimport.cpp.
/// The guest's music library is MediaLibrary.sqlitedb (iOS 5+: the Music / iTunes app).
enum MusicImporter {
    private enum ImportError: LocalizedError {
        case cannotConvert
        case exportFailed
        var errorDescription: String? {
            switch self {
            case .cannotConvert: return "this audio format cannot be converted."
            case .exportFailed: return "converting the audio failed."
            }
        }
    }

    /// Runs the whole import off the main thread; completion is called on the main thread.
    static func importMusic(urls: [URL], profile: String, osVersion: String, hot: Bool,
                            completion: @escaping (MusicImportOutcome) -> Void) {
        Task.detached(priority: .userInitiated) {
            let outcome = await MusicImporter.run(urls: urls, profile: profile, osVersion: osVersion, hot: hot)
            await MainActor.run { completion(outcome) }
        }
    }

    private static func run(urls: [URL], profile: String, osVersion: String, hot: Bool) async -> MusicImportOutcome {
        var outcome = MusicImportOutcome()
        guard !urls.isEmpty else { return outcome }
        let work = FileManager.default.temporaryDirectory
            .appendingPathComponent("purplish-music-\(UUID().uuidString)", isDirectory: true)
        do {
            try FileManager.default.createDirectory(at: work, withIntermediateDirectories: true)
        } catch {
            outcome.fatal = "Could not make a temporary folder: \(error.localizedDescription)"
            return outcome
        }
        defer { try? FileManager.default.removeItem(at: work) }

        var tracks: [PreparedTrack] = []
        for (index, url) in urls.enumerated() {
            do {
                tracks.append(try await prepare(url: url, work: work, index: index))
            } catch {
                outcome.messages.append("Skipped \(url.lastPathComponent): \(error.localizedDescription)")
            }
        }
        if tracks.isEmpty {
            outcome.messages.append("No songs were added.")
            return outcome
        }
        let result = NativeMusicImport.run(tracks: tracks, profile: profile, osVersion: osVersion, hot: hot)
        outcome.added = result.added
        outcome.queued = result.queued
        outcome.report = result.report
        outcome.fatal = result.fatal
        return outcome
    }

    /// Copies the picked file into the work folder, reads its tags and duration, and converts non-MP3/M4A audio.
    private static func prepare(url: URL, work: URL, index: Int) async throws -> PreparedTrack {
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }

        let ext = url.pathExtension.lowercased()
        let source = work.appendingPathComponent("source-\(index).\(ext.isEmpty ? "audio" : ext)")
        try FileManager.default.copyItem(at: url, to: source)
        let asset = AVURLAsset(url: source)

        let duration = try await asset.load(.duration)
        let common = try await asset.load(.commonMetadata)
        let all = try? await asset.load(.metadata)

        func stringValue(_ item: AVMetadataItem) async -> String? {
            if let value = try? await item.load(.stringValue) {
                let s = value.trimmingCharacters(in: .whitespacesAndNewlines)
                if !s.isEmpty { return s }
            }
            if let n = try? await item.load(.numberValue) { return n.stringValue }
            return nil
        }
        func commonString(_ key: AVMetadataKey) async -> String? {
            guard let item = common.first(where: { $0.commonKey == key }) else { return nil }
            return await stringValue(item)
        }
        func taggedString(_ identifiers: [AVMetadataIdentifier]) async -> String? {
            guard let all else { return nil }
            for id in identifiers {
                if let item = all.first(where: { $0.identifier == id }), let s = await stringValue(item) { return s }
            }
            return nil
        }
        func pair(_ identifiers: [AVMetadataIdentifier]) async -> (Int32, Int32) {
            guard let all else { return (0, 0) }
            for id in identifiers {
                guard let item = all.first(where: { $0.identifier == id }) else { continue }
                if let n = try? await item.load(.numberValue) { return (n.int32Value, 0) }
                if let s = await stringValue(item) {
                    let parts = s.split(separator: "/", maxSplits: 1)
                    let a = parts.first.flatMap { Int32(String($0).trimmingCharacters(in: .whitespaces)) } ?? 0
                    let b = parts.count > 1 ? (Int32(String(parts[1]).trimmingCharacters(in: .whitespaces)) ?? 0) : 0
                    if a > 0 { return (a, b) }
                }
            }
            return (0, 0)
        }

        let title = await commonString(.commonKeyTitle) ?? url.deletingPathExtension().lastPathComponent
        let artist = await commonString(.commonKeyArtist) ?? "Unknown Artist"
        let album = await commonString(.commonKeyAlbumName) ?? "Unknown Album"
        let albumArtist = await taggedString([.iTunesMetadataAlbumArtist, .id3MetadataBand]) ?? artist
        let genre = await taggedString([.iTunesMetadataUserGenre, .iTunesMetadataPredefinedGenre, .id3MetadataContentType]) ?? ""
        let creation = await commonString(.commonKeyCreationDate)
        var yearText = creation
        if yearText == nil {
            yearText = await taggedString([.iTunesMetadataReleaseDate, .id3MetadataYear, .id3MetadataRecordingTime])
        }
        let year = yearText.flatMap { firstYear(in: $0) } ?? 0
        let (track, trackCount) = await pair([.iTunesMetadataTrackNumber, .id3MetadataTrackNumber])
        let (disc, discCount) = await pair([.iTunesMetadataDiscNumber, .id3MetadataPartOfASet])

        let seconds = CMTimeGetSeconds(duration)
        let durationMs = (seconds.isFinite && seconds > 0)
            ? Int32(min(Double(Int32.max), (seconds * 1000).rounded())) : 0

        // The Music library identifies the file by item_extra.location_kind_id and item_playback.audio_format.
        // Read the real format, sample rate, bit rate and sample-frame duration instead of leaving them 0.
        var audioFormat: Int32 = 0
        var sampleRate: Int32 = 0
        var bitRate: Int32 = 0
        var channels: Int32 = 0
        var bitsPerChannel: Int32 = 0
        var gaplessHeuristic: Int32 = 0
        var gaplessDelay: Int32 = 0
        var gaplessDrain: Int32 = 0
        var gaplessResynch: Int32 = 0
        if let audioTracks = try? await asset.loadTracks(withMediaType: .audio),
           let track = audioTracks.first,
           let descriptions = try? await track.load(.formatDescriptions),
           let desc = descriptions.first as? CMAudioFormatDescription,
           let asbd = CMAudioFormatDescriptionGetStreamBasicDescription(desc)?.pointee {
            sampleRate = Int32(asbd.mSampleRate.rounded())
            channels = Int32(asbd.mChannelsPerFrame)
            bitsPerChannel = Int32(asbd.mBitsPerChannel)
            let fourcc = asbd.mFormatID
            switch fourcc {
            case 0x616C6163: // 'alac'
                audioFormat = 601
                let bits = bitsPerChannel > 0 ? bitsPerChannel : 16
                bitRate = Int32((Double(sampleRate) * Double(bits) * Double(max(channels, 1))) / 1000.0)
                gaplessHeuristic = 1
            case 0x6D703461, 0x61616368, 0x61616370: // 'mp4a', 'aach', 'aacp'
                audioFormat = fourcc == 0x61616368 ? 508 : (fourcc == 0x61616370 ? 509 : 502)
                gaplessHeuristic = 1
                gaplessDelay = 1024
            case 0x2E6D7033, 0x6D703320: // '.mp3', 'mp3 '
                audioFormat = sampleRate >= 32000 ? 301 : (sampleRate >= 16000 ? 302 : 303)
            case 0x666C6163: // 'flac'
                audioFormat = 602
            case 0x6C70636D: // 'lpcm'
                audioFormat = 701
            default:
                audioFormat = 0
            }
            if bitRate == 0, let rate = try? await track.load(.estimatedDataRate), rate > 0 {
                bitRate = Int32((rate / 1000.0).rounded())
            }
            if bitRate == 0 {
                if audioFormat == 502 || audioFormat == 508 || audioFormat == 509 { bitRate = 256 }
                else if audioFormat == 301 || audioFormat == 302 || audioFormat == 303 { bitRate = 128 }
            }
        }
        let durationFrames = sampleRate > 0
            ? Int64((Double(durationMs) * Double(sampleRate) / 1000.0).rounded()) : 0

        // Album artwork: the common artwork item is the embedded JPEG/PNG. The library stores JPEG originals, so
        // convert any other embedded format before handing the cover to the native importer.
        var artworkURL: URL?
        if let art = common.first(where: { $0.commonKey == .commonKeyArtwork }),
           let data = try? await art.load(.dataValue), !data.isEmpty {
            let out = work.appendingPathComponent("artwork-\(index).jpg")
            if data.prefix(2) == Data([0xFF, 0xD8]) {
                if (try? data.write(to: out)) != nil { artworkURL = out }
            } else if let jpeg = jpegData(from: data), (try? jpeg.write(to: out)) != nil {
                artworkURL = out
            }
        }

        var finalURL = source
        if ext != "mp3" && ext != "m4a" {
            let converted = work.appendingPathComponent("track-\(index).m4a")
            try await transcode(asset, to: converted)
            finalURL = converted
        }
        return PreparedTrack(url: finalURL, title: title, artist: artist, album: album, albumArtist: albumArtist,
                             genre: genre, year: year, track: track, trackCount: trackCount, disc: disc,
                             discCount: discCount, durationMs: durationMs, artworkURL: artworkURL,
                             audioFormat: audioFormat, sampleRate: sampleRate, bitRate: bitRate,
                             durationFrames: durationFrames, gaplessHeuristic: gaplessHeuristic,
                             gaplessDelay: gaplessDelay, gaplessDrain: gaplessDrain, gaplessResynch: gaplessResynch)
    }

    private static func firstYear(in text: String) -> Int32? {
        guard let r = text.range(of: #"(19|20)\d{2}"#, options: .regularExpression) else { return nil }
        return Int32(text[r])
    }

    private static func jpegData(from data: Data) -> Data? {
        guard let source = CGImageSourceCreateWithData(data as CFData, nil),
              let image = CGImageSourceCreateImageAtIndex(source, 0, nil) else { return nil }
        let out = NSMutableData()
        guard let dest = CGImageDestinationCreateWithData(out as CFMutableData, "public.jpeg" as CFString, 1, nil) else { return nil }
        CGImageDestinationAddImage(dest, image, [kCGImageDestinationLossyCompressionQuality: 0.9] as CFDictionary)
        guard CGImageDestinationFinalize(dest) else { return nil }
        return out as Data
    }

    private static func transcode(_ asset: AVURLAsset, to out: URL) async throws {
        guard let session = AVAssetExportSession(asset: asset, presetName: AVAssetExportPresetAppleM4A) else {
            throw ImportError.cannotConvert
        }
        session.outputURL = out
        session.outputFileType = .m4a
        session.shouldOptimizeForNetworkUse = false
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
            session.exportAsynchronously {
                switch session.status {
                case .completed: continuation.resume()
                case .cancelled: continuation.resume(throwing: CancellationError())
                default: continuation.resume(throwing: session.error ?? ImportError.exportFailed)
                }
            }
        }
    }
}

/// Bridges the prepared tracks to native/kern/musicimport.h (purplish_music_import).
private enum NativeMusicImport {
    struct Result {
        var added = 0
        var queued = 0
        var report = ""
        var fatal: String?
    }

    static func run(tracks: [PreparedTrack], profile: String, osVersion: String, hot: Bool) -> Result {
        var root = [CChar](repeating: 0, count: 1024)
        var overlay = [CChar](repeating: 0, count: 1024)
        var erase = false
        guard purplish_fs_paths(profile, &root, &overlay, Int32(root.count), &erase) else {
            return Result(fatal: "This iOS has no files yet.")
        }
        guard !erase else {
            return Result(fatal: "This iOS is queued for a reset. Start it once to finish, then import music.")
        }
        var keep: [UnsafeMutablePointer<CChar>] = []
        func cstr(_ s: String) -> UnsafePointer<CChar>? {
            guard let p = strdup(s) else { return nil }
            keep.append(p)
            return UnsafePointer(p)
        }
        defer { keep.forEach { free($0) } }

        var cTracks: [PurplishMusicTrack] = []
        for t in tracks {
            var c = PurplishMusicTrack()
            c.host_path = cstr(t.url.path)
            c.title = cstr(t.title)
            c.artist = cstr(t.artist)
            c.album = cstr(t.album)
            c.album_artist = cstr(t.albumArtist)
            c.genre = cstr(t.genre)
            c.year = t.year
            c.track = t.track
            c.track_count = t.trackCount
            c.disc = t.disc
            c.disc_count = t.discCount
            c.duration_ms = Int64(t.durationMs)
            c.artwork_path = cstr(t.artworkURL?.path ?? "")
            c.audio_format = t.audioFormat
            c.sample_rate = t.sampleRate
            c.bit_rate = t.bitRate
            c.duration_frames = t.durationFrames
            c.gapless_heuristic = t.gaplessHeuristic
            c.gapless_delay = t.gaplessDelay
            c.gapless_drain = t.gaplessDrain
            c.gapless_resynch = t.gaplessResynch
            cTracks.append(c)
        }
        var report = [CChar](repeating: 0, count: 8192)
        let n: Int32 = cTracks.withUnsafeBufferPointer { buf in
            if hot {
                return purplish_music_queue(root, overlay, osVersion, buf.baseAddress, Int32(buf.count), &report, report.count)
            }
            return purplish_music_import(root, overlay, osVersion, buf.baseAddress, Int32(buf.count), &report, report.count)
        }
        var text = String(cString: report)
        if n < 0 { return Result(fatal: text.isEmpty ? "Could not import music." : text) }
        let major = Int(osVersion.split(separator: ".").first.map(String.init) ?? "0") ?? 0
        if hot {
            var statusText = ""
            if major >= 7 {
                // The native call waited for the helper to reload medialibraryd; read its final line (and poll a
                // little in case the helper is still writing it).
                let deadline = Date().addingTimeInterval(5)
                while true {
                    var status = [CChar](repeating: 0, count: 512)
                    if purplish_music_status(root, overlay, &status, status.count) == 0 {
                        let s = String(cString: status).trimmingCharacters(in: .whitespacesAndNewlines)
                            .replacingOccurrences(of: "\t", with: " ")
                        if !s.isEmpty { statusText = s }
                        if s.hasPrefix("done") || s.hasPrefix("failed") { break }
                    }
                    if Date() >= deadline { break }
                    Thread.sleep(forTimeInterval: 0.25)
                }
            } else {
                // iOS 5/6 still use the StoreServices inbox queue; give the helper a moment to pick the songs up.
                Thread.sleep(forTimeInterval: 1.0)
                var status = [CChar](repeating: 0, count: 512)
                if purplish_music_status(root, overlay, &status, status.count) == 0 {
                    statusText = String(cString: status).trimmingCharacters(in: .whitespacesAndNewlines)
                        .replacingOccurrences(of: "\t", with: " ")
                }
            }
            if !statusText.isEmpty { text += "\nMusic helper: " + statusText }
            var summary = [CChar](repeating: 0, count: 2048)
            if purplish_music_summary(root, overlay, &summary, summary.count) == 0 {
                let s = String(cString: summary).trimmingCharacters(in: .whitespacesAndNewlines)
                if !s.isEmpty { text += "\n" + s }
            }
            if major >= 7 { return Result(added: Int(n), report: text, fatal: nil) }
            return Result(queued: Int(n), report: text, fatal: nil)
        }
        return Result(added: Int(n), report: text, fatal: nil)
    }
}
