# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [26.60.3] - 2026-11-29

### Added

- Added a dimension-transfer inventory guard for packets 30, 144, and 147, with a 10-second disconnect timeout and configuration schema version 3.

## [26.60.2] - 2026-11-25

### Changed

- Migrated package metadata from `tooth.json` to `lip.toml`, which is now the single source of truth for the version and build metadata.
- Package tags now use the catalogue categories of levimc.org/mods: `bugfix` and `game-mechanics`.
- The packaged `manifest.json` version now carries the release version, the short commit hash, and the UTC build time.

## [26.60.1] - 2026-11-04

### Changed

- Updated the LeviLamina dependency to 26.60.

## [26.51.0] - 2026-09-24

### Changed

- Updated the LeviLamina dependency to 26.51.

### Fixed

- Removed the placeholder avatar URL from Tooth package metadata.
- Rebuild Windows version resources when the package version changes.

## [26.40.0] - 2026-09-16

### Changed

- Updated the LeviLamina dependency to 26.40.

## [26.32.0] - 2026-09-13

### Changed

- Updated the LeviLamina dependency to 26.32.

## [26.10.0] - 2026-07-27

### Added

- Added `config.json` for feature switches and gameplay rules.
- Added prioritized AABB rules for explosion protection and wither summoning.
- Added portal mob allowlist and denylist policies.
- Added configurable bonus loot rules with exact and regular-expression block matchers, mining conditions, probabilities, and random stack counts.
- Added the `/stweaks reload` administrator command to reload configuration and runtime rules without reloading the plugin.

### Fixed

- Prevented bundle movement through hoppers and droppers.
- Prevented silverfish spawning from infested blocks when enabled.
- Protected chest opening and hopper pulls when the related chunk is not ready, preventing chunk-copy item duplication.
- Correctly interpret successful PreLoader hook registration results.

### Changed

- Embedded Windows DLL file and product version metadata from `tooth.json` and the current Git revision.
