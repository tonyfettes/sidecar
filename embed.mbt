///|
/// Host operating system and CPU architecture pair used to select a native
/// sidecar executable.
#derive(Eq, Hash, @debug.Debug)
pub struct Platform {
  os : String
  arch : String
}

///|
/// Return the canonical `"<os>-<arch>"` platform key (for example
/// `"macos-aarch64"`, `"linux-x86_64"`, `"windows-x86_64"`).
pub fn Platform::key(self : Platform) -> String {
  "\{self.os}-\{self.arch}"
}

///|
/// A single platform-specific native executable embedded in a `Bundle`.
pub struct Artifact {
  filename : String
  key : String
  bytes : Bytes
  gzip : Bool
}

///|
/// Construct an `Artifact` with a build-time precomputed content `key` so cache
/// hits skip decompression and hashing entirely.
pub fn Artifact::Artifact(
  filename~ : String,
  key~ : String,
  bytes~ : Bytes,
  gzip~ : Bool = true,
) -> Artifact {
  { filename, key, bytes, gzip, }
}

///|
/// A multi-platform collection of embedded native sidecar executables keyed by
/// `Platform::key()` (e.g. `"macos-aarch64"`).
///
/// When `env_override` is set and that environment variable is non-empty at
/// runtime, `Bundle::resolve` returns the override path directly without
/// touching the embedded artifacts or disk cache (ideal for local iteration).
pub struct Bundle {
  name : String
  artifacts : Map[String, Artifact]
  env_override : String?
}

///|
/// Construct a `Bundle` from a platform-keyed map of `Artifact` entries.
pub fn Bundle::Bundle(
  name~ : String,
  artifacts~ : Map[String, Artifact],
  env_override? : String,
) -> Bundle {
  { name, artifacts, env_override, }
}

///|
/// Resolves a native sidecar executable path on disk for the current host
/// `Platform`.
///
/// Built-in implementation: `Bundle` (embedded compressed binaries with
/// precomputed cache keys and optional `env_override`). Downstream libraries
/// with very large native binaries can implement `Plugin` to download or locate
/// binaries on demand and store them via `materialize_cached`.
pub(open) trait Plugin {
  async fn resolve(Self, Platform) -> String
}

///|
pub impl Plugin for Bundle with fn resolve(self, platform) {
  if self.env_override is Some(env_name) &&
    @env.get_env_var(env_name) is Some(override_path) &&
    !override_path.is_empty() {
    return override_path
  }
  let plat_key = platform.key()
  match self.artifacts.get(plat_key) {
    Some(artifact) =>
      materialize_cached(
        name=self.name,
        filename=artifact.filename,
        key=artifact.key,
        artifact.bytes[:],
        gzip=artifact.gzip,
      )
    None => raise UnsupportedPlatform(platform=plat_key)
  }
}

///|
let cached_host_platform : Ref[Platform?] = Ref(None)

///|
/// Detect and cache the current host `Platform` (`os` and `arch`).
pub async fn host_platform() -> Platform {
  if cached_host_platform.val is Some(p) {
    return p
  }
  let os = if @async.platform is Linux {
    "linux"
  } else if @async.platform is MacOS {
    "macos"
  } else if @async.platform is Windows {
    "windows"
  } else {
    "unknown"
  }
  let arch = match @async.platform {
    Windows =>
      match @env.get_env_var("PROCESSOR_ARCHITECTURE") {
        Some("ARM64") | Some("arm64") => "aarch64"
        _ => "x86_64"
      }
    _ => {
      let res = @process.run("uname", ["-m"], stdout=Collect, accepted_exit_code=_ => {
        true
      })
      if res.exit_code != 0 {
        "unknown"
      } else {
        match res.stdout_text().trim().to_owned() {
          "arm64" | "aarch64" => "aarch64"
          "x86_64" | "amd64" => "x86_64"
          other => other
        }
      }
    }
  }
  let platform : Platform = { os, arch, }
  cached_host_platform.val = Some(platform)
  platform
}

///|
let cached_fallback_root : Ref[String?] = Ref(None)

///|
async fn resolve_cache_root() -> String {
  if @env.get_env_var("SIDECAR_CACHE_DIR") is Some(dir) && !dir.is_empty() {
    return dir
  }
  match @async.platform {
    Windows => {
      if @env.get_env_var("LOCALAPPDATA") is Some(d) && !d.is_empty() {
        return "\{d}\\moonbit-sidecar"
      }
      if @env.get_env_var("TEMP") is Some(d) && !d.is_empty() {
        return "\{d}\\moonbit-sidecar"
      }
      if @env.get_env_var("TMP") is Some(d) && !d.is_empty() {
        return "\{d}\\moonbit-sidecar"
      }
    }
    _ => {
      if @env.get_env_var("XDG_CACHE_HOME") is Some(d) && !d.is_empty() {
        return "\{d}/moonbit-sidecar"
      }
      if @env.get_env_var("HOME") is Some(d) && !d.is_empty() {
        return "\{d}/.cache/moonbit-sidecar"
      }
    }
  }
  // Never fall back to a world-writable fixed `/tmp/moonbit-sidecar` path;
  // allocate a private 0o700 temp directory instead.
  if cached_fallback_root.val is Some(dir) {
    return dir
  }
  let dir = @fs.tmpdir(prefix="moonbit-sidecar-")
  if !(@async.platform is Windows) {
    @fs.chmod(dir, 0o700)
  }
  cached_fallback_root.val = Some(dir)
  dir
}

///|
fn join_path(a : String, b : String) -> String {
  let sep = if @async.platform is Windows { "\\" } else { "/" }
  if a.has_suffix("/") || a.has_suffix("\\") {
    "\{a}\{b}"
  } else {
    "\{a}\{sep}\{b}"
  }
}

///|
fn sanitize_key(key : String) -> String {
  if key.length() > 16 {
    key[:16].to_owned()
  } else if key.is_empty() {
    "default"
  } else {
    key
  }
}

///|
fn fnv1a_64_hex(data : BytesView) -> String {
  let mut h = 0xcbf29ce484222325UL
  for b in data {
    h = (h ^ b.to_uint64()) * 0x100000001b3UL
  }
  let hex_chars = "0123456789abcdef"
  let sb = StringBuilder(capacity=16)
  for shift in [60, 56, 52, 48, 44, 40, 36, 32, 28, 24, 20, 16, 12, 8, 4, 0] {
    let nibble = ((h >> shift) & 0xFUL).to_int()
    sb.write_char(hex_chars[nibble].to_int().unsafe_to_char())
  }
  sb.to_string()
}

///|
/// Materialize an executable artifact into the user-private (`0o700`) cache
/// directory using a precomputed cache `key`.
///
/// If the cached file already exists, returns immediately with zero
/// decompression and zero hashing.
pub async fn materialize_cached(
  name~ : String,
  filename~ : String,
  key~ : String,
  bytes : BytesView,
  gzip~ : Bool = false,
) -> String {
  let cache_root = resolve_cache_root()
  let target_dir = join_path(join_path(cache_root, name), sanitize_key(key))
  let target_path = join_path(target_dir, filename)

  if @fs.exists(target_path) {
    return target_path
  }

  @fs.mkdir(cache_root, permission=0o700, recursive=true, allow_existing=true)
  @fs.mkdir(target_dir, permission=0o700, recursive=true, allow_existing=true)
  if !(@async.platform is Windows) {
    @fs.chmod(cache_root, 0o700)
    @fs.chmod(target_dir, 0o700)
  }

  let raw : BytesView = if gzip { @gzip.decompress(bytes)[:] } else { bytes }
  let suffix = bytes_to_hex(os_random_bytes(6)[:])
  let tmp_path = "\{target_path}.tmp.\{suffix}"

  {
    errdefer @fs.remove(tmp_path, allow_missing=true)
    @fs.write_binary(tmp_path, raw, create_mode=@fs.CreateNew, permission=0o700)
    if !(@async.platform is Windows) {
      @fs.chmod(tmp_path, 0o700)
    }
    try @fs.rename(tmp_path, target_path, replace=true) catch {
      err =>
        if @fs.exists(target_path) {
          @fs.remove(tmp_path, allow_missing=true)
          return target_path
        } else {
          raise err
        }
    } noraise {
      _ => ()
    }
  }

  target_path
}

///|
/// Materialize raw (or gzip-compressed) executable bytes into the user-private
/// cache directory, deriving a 64-bit FNV-1a cache key automatically.
pub async fn materialize_bytes(
  name~ : String,
  filename~ : String,
  bytes : BytesView,
  gzip~ : Bool = false,
) -> String {
  let key = fnv1a_64_hex(bytes)
  materialize_cached(name~, filename~, key~, bytes, gzip~)
}
