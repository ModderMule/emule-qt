#!/usr/bin/env bash
set -euo pipefail

# Writes the three winget manifests (version, installer, defaultLocale) for one
# released version, for the FIRST submission of ModderMule.eMuleQt to
# microsoft/winget-pkgs (#323). Later versions go out via the `winget` job of
# .github/workflows/release.yml (winget-releaser copies the previous manifest).
# See docs/winget.md.
#
# Usage:
#   scripts/winget-manifest.sh X.Y.Z [OUTDIR]     (default OUTDIR: build/winget)
#
# Reads SHA256SUMS.txt and the release date from the public GitHub release, so
# the setup exe must be published already. Then on Windows:
#   winget validate --manifest OUTDIR/manifests/m/ModderMule/eMuleQt/X.Y.Z
#   winget install --manifest  OUTDIR/manifests/m/ModderMule/eMuleQt/X.Y.Z   (needs winget settings --enable LocalManifestFiles)
#   wingetcreate submit -t <classic PAT> OUTDIR/manifests/m/ModderMule/eMuleQt/X.Y.Z

VERSION="${1:?usage: $0 X.Y.Z [OUTDIR]}"
OUT="${2:-build/winget}"
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || { echo "not X.Y.Z: $VERSION" >&2; exit 1; }

SLUG="ModderMule/emule-qt"
ID="ModderMule.eMuleQt"
TAG="v${VERSION}"
SETUP="eMuleQt-v${VERSION}-win64-setup.exe"
BASE="https://github.com/${SLUG}/releases/download/${TAG}"
# installer/windows/emuleqt.iss: AppGuid (never changes), AppName, AppPublisher
PRODUCT_CODE="{CB5B0652-B8AA-5EA7-952F-DDB1DFF59929}_is1"
APP_NAME="eMule Qt"
PUBLISHER="eMuleQt team"
MANIFEST_VERSION="1.28.0"

sha="$(curl -fsSL --retry 3 --ssl-revoke-best-effort "${BASE}/SHA256SUMS.txt" | awk -v f="$SETUP" '$2 == f {print toupper($1)}')"
[ -n "$sha" ] || { echo "${SETUP} not in ${BASE}/SHA256SUMS.txt" >&2; exit 1; }

# published_at, e.g. 2026-12-10T12:34:56Z -> 2026-12-10
json="$(curl -fsSL --retry 3 --ssl-revoke-best-effort "https://api.github.com/repos/${SLUG}/releases/tags/${TAG}" || true)"
date="$(grep -m1 -oE '"published_at": *"[0-9]{4}-[0-9]{2}-[0-9]{2}' <<<"$json" | grep -oE '[0-9]{4}-[0-9]{2}-[0-9]{2}' || true)"
[ -n "$date" ] || date="$(date -u +%F)"

dir="${OUT}/manifests/m/ModderMule/eMuleQt/${VERSION}"
mkdir -p "$dir"

header() {
    echo "# yaml-language-server: \$schema=https://aka.ms/winget-manifest.$1.${MANIFEST_VERSION}.schema.json"
    echo
    echo "PackageIdentifier: ${ID}"
    echo "PackageVersion: ${VERSION}"
}

{
    header version
    echo "DefaultLocale: en-US"
    echo "ManifestType: version"
    echo "ManifestVersion: ${MANIFEST_VERSION}"
} > "${dir}/${ID}.yaml"

# UpgradeBehavior install: new setup over the old one (same AppId), keeps the
# user's [Tasks] choice. uninstallPrevious would run unins000 and drop it.
# File types / schemes: registered by the app itself (gui::FileAssociation), not setup
{
    header installer
    echo "InstallerType: inno"
    echo "Scope: machine"
    echo "ElevationRequirement: elevatesSelf"
    echo "MinimumOSVersion: 10.0.17763.0"
    echo "UpgradeBehavior: install"
    echo "ProductCode: '${PRODUCT_CODE}'"
    echo "AppsAndFeaturesEntries:"
    echo "- DisplayName: ${APP_NAME}"
    echo "  Publisher: ${PUBLISHER}"
    echo "  ProductCode: '${PRODUCT_CODE}'"
    echo "FileExtensions:"
    echo "- torrent"
    echo "- nzb"
    echo "- dlc"
    echo "Protocols:"
    echo "- ed2k"
    echo "- ed3k"
    echo "- magnet"
    echo "ReleaseDate: ${date}"
    echo "Installers:"
    echo "- Architecture: x64"
    echo "  InstallerUrl: ${BASE}/${SETUP}"
    echo "  InstallerSha256: ${sha}"
    echo "ManifestType: installer"
    echo "ManifestVersion: ${MANIFEST_VERSION}"
} > "${dir}/${ID}.installer.yaml"

{
    header defaultLocale
    echo "PackageLocale: en-US"
    echo "Publisher: ${PUBLISHER}"
    echo "PublisherUrl: https://emule-qt.org"
    echo "PublisherSupportUrl: https://github.com/${SLUG}/issues"
    echo "PackageName: ${APP_NAME}"
    echo "PackageUrl: https://emule-qt.org"
    echo "License: GPL-2.0"
    echo "LicenseUrl: https://github.com/${SLUG}/blob/main/LICENSE"
    echo "ShortDescription: Cross-platform eMule client (eD2K, Kad, BitTorrent, Usenet)"
    echo "Tags:"
    for t in ed2k emule kad p2p bittorrent usenet; do echo "- $t"; done
    echo "ReleaseNotesUrl: https://github.com/${SLUG}/releases/tag/${TAG}"
    echo "ManifestType: defaultLocale"
    echo "ManifestVersion: ${MANIFEST_VERSION}"
} > "${dir}/${ID}.locale.en-US.yaml"

echo "Wrote ${dir}:"
ls -1 "$dir"
