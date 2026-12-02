#pragma once
// updater.h -- OTA update: manifest check + game/firmware download
// Two OTA paths:
//   1. Game files (HTML on LittleFS): HTTPS download to LittleFS
//   2. Firmware binary: HTTPS download to inactive OTA partition (dual-partition rollback)

#include <Arduino.h>
#include <vector>
#include <functional>

namespace Updater {

// ============================================================
// TYPES
// ============================================================

struct UpdateFile {
    String name;
    int localVer  = 0;
    int remoteVer = 0;
    bool firmware   = false;   // true = firmware binary, false = game file
    bool deleteFile = false;   // true = file removed from manifest
    String sha256;             // file_sha256 from the signed manifest: lowercase hex of the delivered bytes
    int size = 0;              // file_size from the signed manifest: exact byte count
};

struct CheckResult {
    std::vector<UpdateFile> available;
    bool offline = true;       // true until a manifest was accepted
    // True only when that manifest came back HTTP 200 on the certificate-checked
    // connection. A signature accepted over the unchecked fallback is not enough
    // to confirm a new image: the first boot must prove the certificate path.
    bool verified = false;
};

// ============================================================
// PUBLIC API
// ============================================================

/// Check manifest against local version tracking.
/// Fetches https://mundmaus.de/ota/manifest.json with Basic Auth.
/// Returns list of files needing update + offline flag.
/// Optional `telemetry` is appended as query string so the OTA server's
/// access log records sensor health snapshots (no usage data).
CheckResult checkManifest(const String& telemetry = "");

/// First boot of a new image: fetches the manifest until one fetch came over the
/// certificate-checked connection (result.verified), at most `attempts` times with
/// `pauseMs` between them. A single failed fetch must not roll a good update back.
CheckResult checkManifestVerified(const String& telemetry, int attempts, uint32_t pauseMs);

/// Download and install game file updates to LittleFS.
/// Skips firmware entries.
/// progressCb(filename, current, total) called per file.
/// Returns true if all downloads succeeded.
bool installGameUpdates(const std::vector<UpdateFile>& files,
                        std::function<void(const String&, int, int)> progressCb = nullptr);

/// Download and install firmware update to inactive OTA partition.
/// Returns true if update was written. Caller should reboot after.
/// Automatic rollback if new firmware fails to boot.
bool installFirmwareUpdate(const UpdateFile& fw,
                           std::function<void(int, int)> progressCb = nullptr);

/// Mark current firmware partition as valid (cancel rollback).
/// Call after successful boot in setup().
void markBootOk();

/// Boot-crash-loop guard. Call FIRST in setup(), before any crash-prone init.
/// Bumps a persistent counter; if an OTA image boot-loops (never reaches
/// bootCrashCounterReset), rolls back to the known-good partition.
void checkBootCrashLoop();

/// Clear the boot-crash counter once the image has proven stable. Call from
/// loop() after ~60 s of uptime.
void bootCrashCounterReset();

/// Fetch remote settings from OTA server and apply (non-locally-overridden).
/// Returns number of settings applied, or -1 on fetch error.
int fetchRemoteSettings();

/// Save local version tracking to NVS.
void saveVersions();

}  // namespace Updater
