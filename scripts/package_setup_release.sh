#!/usr/bin/env bash
# Thin wrapper around the shared psxrecomp setup-host packager.
# Autofilled by tools/new_project_layout/setup_project.{sh,ps1}.
#
# Usage:
#   scripts/package_setup_release.sh <build-dir> <artifact-tag> [recompiler-build-dir]
#
# Writes: dist/tsr-<VERSION>-<artifact-tag>.zip
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${1:-}"
ARTIFACT_TAG="${2:-}"
RECOMPILER_BUILD="${3:-build-recompiler}"

if [[ -z "${BUILD_DIR}" || -z "${ARTIFACT_TAG}" ]]; then
  echo "usage: $0 <build-dir> <artifact-tag> [recompiler-build-dir]" >&2
  exit 2
fi

# mods/ is staged by the framework packager by default (catalog next to the
# exe, plus the source catalog for the setup-host rebuild) -- no flag needed.
# --project-dir src ships game-owned trusted-plugin sources; CMakeLists.txt
# references them unconditionally, so the rebuild cannot configure without it.
# copy_proj skips a path that does not exist, so it is inert for titles with
# no src/.
PACKAGER="${ROOT}/psxrecomp/tools/package_setup_host.sh"
if [[ ! -f "${PACKAGER}" ]]; then
  echo "error: missing ${PACKAGER} (psxrecomp submodule)" >&2
  exit 1
fi
chmod +x "${PACKAGER}" 2>/dev/null || true

EXTRA_PROJECT=()
if [[ -f "${ROOT}/catalog_identity.json" ]]; then
  EXTRA_PROJECT+=(--project-file catalog_identity.json)
fi
if [[ -f "${ROOT}/framework_pins.txt" ]]; then
  EXTRA_PROJECT+=(--project-file framework_pins.txt)
fi
# RecompLauncher (and launchers that read its file): at the top of the zip.
if [[ -f "${ROOT}/recomplauncher.json" ]]; then
  EXTRA_PROJECT+=(--project-file recomplauncher.json)
fi
# Optional in-game options defaults (titles that POST_BUILD-copy this file).
if [[ -f "${ROOT}/game_options.toml" ]]; then
  EXTRA_PROJECT+=(--project-file game_options.toml)
fi
# Game-owned C that CMakeLists.txt compiles into the runtime — mod activation
# plugins live here (CODEGEN_SETUP_SOURCES "src/<game>_mods.c"). Leaving this
# out ships a CMakeLists that references a file the zip does not contain, so
# the build dies at configure with "Cannot find source file".
if [[ -d "${ROOT}/src" ]]; then
  EXTRA_PROJECT+=(--project-dir src)
fi
# Same for plugins/: CMakeLists.txt compiles the widescreen plugin and the
# native scenery renderer from there.
if [[ -d "${ROOT}/plugins" ]]; then
  EXTRA_PROJECT+=(--project-dir plugins)
fi
# launcher/: the launcher's texts in six languages (CMakeLists.txt compiles
# launcher_i18n.cpp in place of recomp-ui's).
if [[ -d "${ROOT}/launcher" ]]; then
  EXTRA_PROJECT+=(--project-dir launcher)
fi
# Preloaded mod packages (mods/preloaded/packages/<id>). The activation plugin
# above is compiled in, but selects itself through these marker files; without
# them the mod is built and never enabled.
if [[ -d "${ROOT}/mods" ]]; then
  EXTRA_PROJECT+=(--project-dir mods)
fi
# Desktop/app icon sources. CMakeLists.txt passes APP_ICON
# "${CMAKE_CURRENT_SOURCE_DIR}/assets/psxrecomp.ico" unguarded, so a zip
# without assets/ cannot configure. runtime.cmake also stages the sibling
# psxrecomp.png from this directory as the SDL window icon, so the rebuilt exe
# would otherwise come out unbranded even if configure had survived.
if [[ -d "${ROOT}/assets" ]]; then
  EXTRA_PROJECT+=(--project-dir assets)
fi
# Generated symbol headers. Game-owned C in src/ includes these by relative
# path ("../psx_symbols.h"), so they are compile inputs of the shipped tree even
# though nothing in CMakeLists.txt names them.
for _sym in psx_symbols.h psx_symbols_overlays.h; do
  if [[ -f "${ROOT}/${_sym}" ]]; then
    EXTRA_PROJECT+=(--project-file "${_sym}")
  fi
done

# The other discs' projects (versions/USA, versions/FrDe): sources made fresh
# from this project by tools/make_disc_project.py --kit, from each disc's
# probe (disc/probes/<serial>: probe output + boot executable, never shipped).
# The setup builds the ones whose disc the player selects. They are made in
# dist/kit-versions and staged after the packager: this project's own
# versions/ may hold local builds and extracted discs, never to be shipped.
KIT_VERSIONS="${ROOT}/dist/kit-versions/versions"
rm -rf "${ROOT}/dist/kit-versions"
for _probe in "${ROOT}"/disc/probes/*/; do
  _serial="$(basename "${_probe}")"
  case "${_serial}" in
    SLUS-01214) _dir=USA; _exe=SLUS_012.14 ;;
    SLES-03397) _dir=FrDe; _exe=SLES_033.97 ;;
    *) continue ;;
  esac
  python "${ROOT}/tools/make_disc_project.py" --disc "${_serial}" --exe "${_probe}${_exe}" \
    --probe "${_probe}" --out "${KIT_VERSIONS}/${_dir}" --kit > /dev/null
done
# PAL 60 Hz: the European projects with the American timing (pal60/)
if [[ -d "${ROOT}/pal60/eu" ]]; then
  python "${ROOT}/tools/make_pal60_kit.py" --kind eu --out "${KIT_VERSIONS}/PAL60" > /dev/null
fi
if [[ -d "${ROOT}/pal60/frde" && -d "${KIT_VERSIONS}/FrDe" ]]; then
  python "${ROOT}/tools/make_pal60_kit.py" --kind frde --base "${KIT_VERSIONS}/FrDe" \
    --out "${KIT_VERSIONS}/PAL60FrDe" > /dev/null
fi

cd "${ROOT}"
_status=0
bash "${PACKAGER}" \
  --root "${ROOT}" \
  --build-dir "${BUILD_DIR}" \
  --artifact "${ARTIFACT_TAG}" \
  --zip-prefix tsr \
  --exe-name ToyStoryRacer_Recompiled \
  --display-name "ToyStoryRacer Recompiled" \
  --recompiler-build "${RECOMPILER_BUILD}" \
  --version-env RELEASE_VERSION \
  --disc-hint "your legally owned ToyStoryRacer disc" \
  --project-file CMakeLists.txt \
  --project-file game.toml \
  --project-file VERSION \
  --project-file codegen_setup.c \
  --project-file codegen_setup.h \
  --project-file README.md \
  --project-dir seeds \
  --project-dir launcher_assets \
  "${EXTRA_PROJECT[@]}" || _status=$?

# The versions into the stage, then the zip again with them (python: the
# packager's zip may be missing; it then stops after staging).
STAGE_DIR="${ROOT}/dist/stage-setup-${ARTIFACT_TAG}"
if [[ ! -d "${STAGE_DIR}" ]]; then
  exit "${_status:-1}"
fi
if [[ -d "${KIT_VERSIONS}" ]]; then
  rm -rf "${STAGE_DIR}/versions"
  cp -a "${KIT_VERSIONS}" "${STAGE_DIR}/versions"
fi
# The mod catalog as this build made it (this project's own mods/ holds a
# play install's catalog, its backups and its option choices).
rm -rf "${STAGE_DIR}"/mods/bundled.*.bak "${STAGE_DIR}"/mods/state.toml*
if [[ -d "${BUILD_DIR}/mods/bundled" ]]; then
  rm -rf "${STAGE_DIR}/mods/bundled"
  cp -a "${BUILD_DIR}/mods/bundled" "${STAGE_DIR}/mods/bundled"
fi
python "${ROOT}/tools/fix_readme_setup.py" "${STAGE_DIR}/README-SETUP.txt"
_version="${RELEASE_VERSION:-$(tr -d '\r\n' < "${ROOT}/VERSION")}"
python "${ROOT}/tools/zip_stage.py" "${STAGE_DIR}" "${ROOT}/dist/tsr-${_version}-${ARTIFACT_TAG}.zip"
