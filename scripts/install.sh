#!/usr/bin/env sh
set -eu

REPO="neurovariant/Superior"
SUP_VERSION="${SUP_VERSION:-latest}"
SUP_INSTALL_DIR="${SUP_INSTALL_DIR:-${HOME}/.local/bin}"

tmpdir=""
stage_dir=""
install_dir=""
created_install_dir=0

err() {
  printf 'install.sh: error: %s\n' "$*" >&2
  exit 1
}

info() {
  printf 'install.sh: %s\n' "$*"
}

cleanup() {
  if [ -n "$stage_dir" ] && [ -d "$stage_dir" ]; then
    rm -rf "$stage_dir"
  fi
  if [ "$created_install_dir" -eq 1 ] && [ -n "$install_dir" ] && [ -d "$install_dir" ]; then
    rmdir "$install_dir" 2>/dev/null || true
  fi
  if [ -n "$tmpdir" ] && [ -d "$tmpdir" ]; then
    rm -rf "$tmpdir"
  fi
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

report_compat_error() {
  bin_path="$1"
  bin_name="$2"
  rc="$3"
  output="$4"
  target_id="$5"

  ldd_hint=""
  libc_hint=""
  if [ "$(uname -s)" = "Linux" ]; then
    if command -v getconf >/dev/null 2>&1; then
      host_glibc="$(getconf GNU_LIBC_VERSION 2>/dev/null || true)"
      if [ -n "$host_glibc" ]; then
        libc_hint="Host libc: ${host_glibc}."
      fi
    fi
    if [ -z "$libc_hint" ] && command -v ldd >/dev/null 2>&1; then
      ldd_ver="$(ldd --version 2>&1 | head -n 1 || true)"
      if [ -n "$ldd_ver" ]; then
        libc_hint="Host ldd: ${ldd_ver}."
      fi
    fi
    if command -v ldd >/dev/null 2>&1; then
      ldd_missing="$(ldd "$bin_path" 2>&1 | grep -E 'not found|GLIBC_|GLIBCXX_|CXXABI_' || true)"
      if [ -n "$ldd_missing" ]; then
        ldd_hint="$ldd_missing"
      fi
    fi
  fi

  printf 'install.sh: error: pre-install compatibility check failed for %s (exit %s); existing installation was not modified.\n' "$bin_name" "$rc" >&2
  if [ -n "$output" ]; then
    printf 'install.sh: output: %s\n' "$output" >&2
  fi
  if [ -n "$ldd_hint" ]; then
    printf 'install.sh: ldd: %s\n' "$ldd_hint" >&2
  fi
  if [ -n "$libc_hint" ]; then
    printf 'install.sh: %s\n' "$libc_hint" >&2
  fi

  case "${output} ${ldd_hint} ${libc_hint}" in
    *GLIBC_*|*GLIBCXX_*|*CXXABI_*)
      printf 'install.sh: hint: prebuilt Linux binaries require glibc >= 2.35 and libstdc++ (Ubuntu 22.04+ / Debian 12+).\n' >&2
      printf 'install.sh: hint: build from source (cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DSUP_BUILD_DAEMON=OFF) or use Docker.\n' >&2
      ;;
    *musl*|*ld-musl*|*"not found"*|*"No such file"*)
      if [ "$(uname -s)" = "Linux" ]; then
        printf 'install.sh: hint: prebuilt Linux binaries require glibc (musl/Alpine or missing dynamic linker is not supported).\n' >&2
        printf 'install.sh: hint: build from source or use Docker instead.\n' >&2
      fi
      ;;
    *"Exec format error"*|*"cannot execute binary file"*)
      printf 'install.sh: hint: downloaded binary for %s cannot execute on this host.\n' "$target_id" >&2
      ;;
  esac
  exit 1
}

verify_staged_binary() {
  bin_path="$1"
  bin_name="$2"
  expected_prefix="$3"
  target_id="$4"

  if [ ! -f "$bin_path" ] || [ ! -s "$bin_path" ]; then
    err "staged binary '${bin_name}' is missing or empty."
  fi

  set +e
  ver_out="$(LD_BIND_NOW=1 "$bin_path" --version 2>&1)"
  ver_rc=$?
  set -e

  if [ "$ver_rc" -ne 0 ]; then
    report_compat_error "$bin_path" "$bin_name" "$ver_rc" "$ver_out" "$target_id"
  fi

  case "$ver_out" in
    "${expected_prefix} "*) ;;
    *)
      err "pre-install check failed for '${bin_name}': unexpected --version output '${ver_out}'."
      ;;
  esac
}

verify_staged_binaries() {
  dir="$1"
  has_mcp="$2"
  target_id="$3"

  verify_staged_binary "${dir}/sup" "sup" "sup" "$target_id"

  if [ "$has_mcp" -eq 1 ]; then
    verify_staged_binary "${dir}/sup-mcp" "sup-mcp" "sup-mcp" "$target_id"

    set +e
    mcp_via_sup="$(LD_BIND_NOW=1 "${dir}/sup" mcp --version 2>&1)"
    mcp_rc=$?
    set -e

    if [ "$mcp_rc" -ne 0 ]; then
      report_compat_error "${dir}/sup-mcp" "sup mcp" "$mcp_rc" "$mcp_via_sup" "$target_id"
    fi

    case "$mcp_via_sup" in
      "sup-mcp "*) ;;
      *)
        err "pre-install check failed for 'sup mcp': unexpected --version output '${mcp_via_sup}'."
        ;;
    esac
  fi
}

rollback_install() {
  dest_dir="$1"
  backup_dir="$2"
  moved_list="$3"

  for prev in $moved_list; do
    if [ -e "${backup_dir}/${prev}" ] || [ -L "${backup_dir}/${prev}" ]; then
      mv -f "${backup_dir}/${prev}" "${dest_dir}/${prev}" 2>/dev/null || true
    else
      rm -f "${dest_dir}/${prev}" 2>/dev/null || true
    fi
  done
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

  trap cleanup EXIT
  trap 'exit 130' INT
  trap 'exit 143' TERM

  tmpdir="$(mktemp -d)"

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

  install_dir="${SUP_INSTALL_DIR%/}"
  if [ -z "$install_dir" ]; then
    install_dir="/"
  fi

  if [ ! -d "$install_dir" ]; then
    mkdir -p "$install_dir"
    created_install_dir=1
  fi

  # Stage binaries inside install_dir so pre-install verification works even when
  # /tmp is mounted noexec and final moves are atomic same-filesystem renames.
  stage_dir="$(mktemp -d "${install_dir}/.sup-install.XXXXXX")"

  bins_to_install=""
  has_mcp=0
  for bin in sup sup-mcp; do
    if [ -f "${bin_src}/${bin}" ]; then
      if [ -d "${install_dir}/${bin}" ]; then
        err "install destination '${install_dir}/${bin}' is a directory."
      fi
      cp "${bin_src}/${bin}" "${stage_dir}/${bin}"
      chmod 0755 "${stage_dir}/${bin}"
      bins_to_install="${bins_to_install} ${bin}"
      if [ "$bin" = "sup-mcp" ]; then
        has_mcp=1
      fi
    fi
  done

  info "Verifying downloaded binaries before installation..."
  verify_staged_binaries "$stage_dir" "$has_mcp" "$target"
  info "Verified binary compatibility."

  backup_dir="${stage_dir}/.backup"
  mkdir -p "$backup_dir"
  for bin in $bins_to_install; do
    dst="${install_dir}/${bin}"
    if [ -f "$dst" ] || [ -L "$dst" ]; then
      cp -P -p "$dst" "${backup_dir}/${bin}"
    fi
  done

  installed=""
  for bin in $bins_to_install; do
    if ! mv -f "${stage_dir}/${bin}" "${install_dir}/${bin}"; then
      rollback_install "$install_dir" "$backup_dir" "$installed"
      err "failed to atomically install '${bin}' into ${install_dir}; restored previous state."
    fi
    installed="${installed} ${bin}"
  done

  created_install_dir=0
  rm -rf "$stage_dir"
  stage_dir=""

  info "Installed${installed} into ${install_dir}"
  info "Note: supd (HTTP search daemon) is distributed via Docker, Homebrew, or source build."
  info "Telemetry is off by default. Optional: run 'sup telemetry on' to share anonymous daily version counts."
  if [ -e "${install_dir}/sup-aot" ] || [ -e "${install_dir}/sup-metal" ]; then
    info "Note: legacy 'sup-aot' / 'sup-metal' found in ${install_dir}; in v0.3.0 AOT indexing is unified into 'sup' and 'sup-metal' moved to benchmarks/metal/ (you may remove old binaries)."
  fi
  "${install_dir}/sup" --version

  case ":${PATH:-}:" in
    *":${install_dir}:"*) ;;
    *)
      printf '\nAdd %s to your PATH to run sup directly:\n' "$install_dir"
      printf '  export PATH="%s:$PATH"\n' "$install_dir"
      ;;
  esac
}

main "$@"
