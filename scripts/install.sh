#!/usr/bin/env sh
set -eu

REPO="neurovariant/Superior"
SUP_VERSION="${SUP_VERSION:-latest}"
SUP_INSTALL_DIR="${SUP_INSTALL_DIR:-${HOME}/.local/bin}"

err() {
  printf 'install.sh: error: %s\n' "$*" >&2
  exit 1
}

info() {
  printf 'install.sh: %s\n' "$*"
}

detect_target() {
  os_raw="$(uname -s)"
  arch_raw="$(uname -m)"

  case "$os_raw" in
    Linux)  os="linux" ;;
    Darwin) os="macos" ;;
    MINGW*|MSYS*|CYGWIN*|Windows_NT)
      err "Windows is not supported. Supported targets: linux-x86_64, linux-arm64, macos-arm64."
      ;;
    *)
      err "unsupported OS '${os_raw}'. Supported targets: linux-x86_64, linux-arm64, macos-arm64."
      ;;
  esac

  case "$arch_raw" in
    x86_64|amd64)   arch="x86_64" ;;
    arm64|aarch64)  arch="arm64" ;;
    *)
      err "unsupported CPU architecture '${arch_raw}'. Supported targets: linux-x86_64, linux-arm64, macos-arm64."
      ;;
  esac

  if [ "$os" = "macos" ] && [ "$arch" != "arm64" ]; then
    err "Intel macOS (macos-${arch}) prebuilt binaries are not published; build from source instead."
  fi

  printf '%s-%s\n' "$os" "$arch"
}

download_file() {
  url="$1"
  dest="$2"
  if command -v curl >/dev/null 2>&1; then
    curl -fsSL "$url" -o "$dest"
  elif command -v wget >/dev/null 2>&1; then
    wget -qO "$dest" "$url"
  else
    err "neither curl nor wget is available."
  fi
}

sha256_file() {
  file="$1"
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$file" | awk '{print $1}'
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$file" | awk '{print $1}'
  else
    err "neither sha256sum nor shasum is available to verify archive integrity."
  fi
}

main() {
  target="$(detect_target)"
  archive="sup-${target}.tar.gz"

  if [ -n "${SUP_RELEASE_BASE_URL:-}" ]; then
    base_url="${SUP_RELEASE_BASE_URL%/}"
  elif [ "$SUP_VERSION" = "latest" ]; then
    base_url="https://github.com/${REPO}/releases/latest/download"
  else
    base_url="https://github.com/${REPO}/releases/download/${SUP_VERSION}"
  fi

  tmpdir="$(mktemp -d)"
  trap 'rm -rf "$tmpdir"' EXIT INT TERM

  info "Downloading ${archive} (${target})..."
  download_file "${base_url}/${archive}" "${tmpdir}/${archive}"
  download_file "${base_url}/SHA256SUMS" "${tmpdir}/SHA256SUMS"

  expected_sha="$(awk -v name="$archive" '$2 == name || $2 == ("*" name) { print $1; exit }' "${tmpdir}/SHA256SUMS")"
  if [ -z "$expected_sha" ]; then
    err "checksum entry for '${archive}' not found in SHA256SUMS."
  fi

  actual_sha="$(sha256_file "${tmpdir}/${archive}")"
  if [ "$actual_sha" != "$expected_sha" ]; then
    err "SHA-256 mismatch for ${archive}: expected ${expected_sha}, got ${actual_sha}."
  fi
  info "Verified SHA-256 checksum."

  extract_dir="${tmpdir}/extract"
  mkdir -p "$extract_dir"
  tar -xzf "${tmpdir}/${archive}" -C "$extract_dir"

  if [ -f "${extract_dir}/sup-${target}/sup" ]; then
    bin_src="${extract_dir}/sup-${target}"
  elif [ -f "${extract_dir}/sup" ]; then
    bin_src="${extract_dir}"
  else
    err "extracted archive did not contain 'sup' binary."
  fi

  mkdir -p "$SUP_INSTALL_DIR"
  installed=""
  for bin in sup sup-mcp; do
    if [ -f "${bin_src}/${bin}" ]; then
      cp "${bin_src}/${bin}" "${SUP_INSTALL_DIR}/${bin}"
      chmod 0755 "${SUP_INSTALL_DIR}/${bin}"
      installed="${installed} ${bin}"
    fi
  done

  info "Installed${installed} into ${SUP_INSTALL_DIR}"
  info "Note: supd (HTTP search daemon) is distributed via Docker, Homebrew, or source build."
  info "Telemetry is off by default. Optional: run 'sup telemetry on' to share anonymous daily version counts."
  if [ -e "${SUP_INSTALL_DIR}/sup-aot" ] || [ -e "${SUP_INSTALL_DIR}/sup-metal" ]; then
    info "Note: legacy 'sup-aot' / 'sup-metal' found in ${SUP_INSTALL_DIR}; in v0.3.0 AOT indexing is unified into 'sup' and 'sup-metal' moved to benchmarks/metal/ (you may remove old binaries)."
  fi
  "${SUP_INSTALL_DIR}/sup" --version

  case ":${PATH:-}:" in
    *":${SUP_INSTALL_DIR}:"*) ;;
    *)
      printf '\nAdd %s to your PATH to run sup directly:\n' "$SUP_INSTALL_DIR"
      printf '  export PATH="%s:$PATH"\n' "$SUP_INSTALL_DIR"
      ;;
  esac
}

main "$@"
