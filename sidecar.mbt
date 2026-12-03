///|
const TOKEN_LEN : Int32 = 32

///|
#non_exhaustive
#derive(Eq, @debug.Debug)
pub(all) suberror SidecarError {
  /// No artifact is available in the `Bundle` for `platform`.
  UnsupportedPlatform(platform~ : String)
  /// OS cryptographically secure random byte source is unavailable.
  EntropyUnavailable
}

///|
priv enum ChildHandle {
  Managed(@process.Process)
  Orphan(@process.OrphanProcess)
}

///|
/// Handle to a running process-isolated native sidecar and its mutually
/// authenticated raw loopback TCP stream.
struct Sidecar {
  conn : @socket.Tcp
  child : ChildHandle
  mut closed : Bool
  mut orphan_exit : Int32?
}

///|
/// Return the raw loopback `@socket.Tcp` connected to the sidecar process.
///
/// The mutual 32-byte token handshake has already completed; callers own the
/// entire application-layer wire protocol over this TCP stream.
pub fn Sidecar::tcp(self : Sidecar) -> @socket.Tcp {
  self.conn
}

///|
/// Return the OS process ID of the sidecar process.
pub fn Sidecar::pid(self : Sidecar) -> Int32 {
  match self.child {
    Managed(proc) => proc.pid
    Orphan(proc) => proc.pid
  }
}

///|
/// Synchronously close the TCP connection, signaling EOF to the sidecar
/// process. Safe to use with `defer sidecar.close()`.
pub fn Sidecar::close(self : Sidecar) -> Unit {
  if !self.closed {
    self.closed = true
    self.conn.close()
  }
}

///|
/// Wait for the sidecar child process to exit and return its exit code.
/// Idempotent for both `spawn` and `open` handles.
pub async fn Sidecar::wait(self : Sidecar) -> Int32 {
  match self.child {
    Managed(proc) => proc.wait()
    Orphan(proc) =>
      match self.orphan_exit {
        Some(code) => code
        None => {
          let code = proc.wait()
          proc.close()
          self.orphan_exit = Some(code)
          code
        }
      }
  }
}

///|
async fn os_random_bytes(n : Int32) -> Bytes {
  if @env.rand(n) is Some(bytes) && bytes.length() == n {
    return bytes
  }
  if !(@async.platform is Windows) {
    let file = @fs.open("/dev/urandom", mode=ReadOnly) catch {
      _ => raise EntropyUnavailable
    }
    defer file.close()
    return file.read_exactly(n) catch { _ => raise EntropyUnavailable }
  }
  raise EntropyUnavailable
}

///|
fn bytes_to_hex(bytes : BytesView) -> String {
  let hex_chars = "0123456789abcdef"
  let sb = StringBuilder(capacity=bytes.length() * 2)
  for b in bytes {
    let v = b.to_int()
    let hi = (v >> 4) & 0xF
    let lo = v & 0xF
    sb.write_char(hex_chars[hi].to_int().unsafe_to_char())
    sb.write_char(hex_chars[lo].to_int().unsafe_to_char())
  }
  sb.to_string()
}

///|
fn ct_equal(a : BytesView, b : BytesView) -> Bool {
  if a.length() != b.length() {
    return false
  }
  let mut diff : Byte = b'\x00'
  for i in 0..<a.length() {
    diff = diff | (a[i] ^ b[i])
  }
  diff == b'\x00'
}

///|
fn build_env_map(
  extra_env : Map[String, String]?,
  port : UInt16,
  token_hex : String,
) -> Map[String, String] {
  let env_map : Map[String, String] = Map([])
  if extra_env is Some(m) {
    for k, v in m {
      env_map[k] = v
    }
  }
  env_map["SIDECAR_PORT"] = port.to_string()
  env_map["SIDECAR_TOKEN"] = token_hex
  env_map
}

///|
/// Accept connections on `listener` until a peer presents `client_token`
/// (verified in constant time), then reply with `server_token` to complete
/// mutual authentication.
///
/// Unauthenticated or slow rogue connections are closed individually without
/// aborting startup (local DoS resilience).
async fn accept_handshake(
  listener : @socket.TcpServer,
  client_token : BytesView,
  server_token : BytesView,
  startup_timeout_ms : Int32,
) -> @socket.Tcp {
  let per_conn_timeout = if startup_timeout_ms < 1000 {
    startup_timeout_ms
  } else {
    1000
  }
  @async.with_timeout(startup_timeout_ms, () => {
    for ;; {
      let conn = listener.accept()
      let peer_token_opt = {
        errdefer conn.close()
        @async.with_timeout_opt(per_conn_timeout, () => {
          Some(conn.read_exactly(TOKEN_LEN)) catch {
            _ => None
          }
        })
      }
      if peer_token_opt is Some(Some(peer_token)) &&
        ct_equal(peer_token[:], client_token) {
        errdefer conn.close()
        conn.write(server_token)
        return conn
      }
      conn.close()
    }
  })
}

///|
/// Spawn an isolated native sidecar executable managed by `group`, complete
/// the mutual 32-byte CSPRNG token handshake over loopback TCP, and return a
/// `Sidecar` handle exposing the raw `@socket.Tcp` stream.
///
/// `stdin`, `stdout`, and `stderr` default to `Inherit` so terminal/TTY
/// sidecars directly inherit the controlling console.
pub async fn spawn_path(
  group : @async.TaskGroup,
  executable_path : String,
  extra_env? : Map[String, String],
  stdin? : @process.ProcessInput,
  stdout? : @process.ProcessOutput,
  stderr? : @process.ProcessOutput,
  cwd? : StringView,
  startup_timeout_ms~ : Int32 = 5000,
  shutdown_timeout_ms~ : Int32 = 2000,
) -> Sidecar {
  let tokens = os_random_bytes(TOKEN_LEN * 2)
  let client_token = tokens[:TOKEN_LEN]
  let server_token = tokens[TOKEN_LEN:]
  let token_hex = bytes_to_hex(tokens[:])

  let listener = @socket.TcpServer(@socket.Addr::parse("127.0.0.1:0"))
  let port = listener.local_addr().port
  let env_map = build_env_map(extra_env, port, token_hex)

  let child = @process.spawn(
    group,
    executable_path,
    [],
    extra_env=env_map,
    inherit_env=true,
    stdin?,
    stdout?,
    stderr?,
    cwd?,
    cancel_handler=@process.graceful_cancel(timeout=shutdown_timeout_ms),
    no_wait=true,
  )

  let conn = {
    defer listener.close()
    errdefer child.cancel()
    accept_handshake(listener, client_token, server_token, startup_timeout_ms)
  }

  let sidecar : Sidecar = {
    conn,
    child: Managed(child),
    closed: false,
    orphan_exit: None,
  }
  group.add_defer(() => sidecar.close())
  sidecar
}

///|
/// Resolve `plugin` for the current host `Platform` and spawn it managed by
/// `group`.
pub async fn[T : Plugin] spawn(
  group : @async.TaskGroup,
  plugin : T,
  extra_env? : Map[String, String],
  stdin? : @process.ProcessInput,
  stdout? : @process.ProcessOutput,
  stderr? : @process.ProcessOutput,
  cwd? : StringView,
  startup_timeout_ms~ : Int32 = 5000,
  shutdown_timeout_ms~ : Int32 = 2000,
) -> Sidecar {
  let platform = host_platform()
  let path = plugin.resolve(platform)
  spawn_path(
    group,
    path,
    extra_env?,
    stdin?,
    stdout?,
    stderr?,
    cwd?,
    startup_timeout_ms~,
    shutdown_timeout_ms~,
  )
}

///|
/// Open a standalone isolated native sidecar executable not tied to a
/// `@async.TaskGroup`. The caller is responsible for calling `sidecar.close()`
/// and `sidecar.wait()`.
pub async fn open_path(
  executable_path : String,
  extra_env? : Map[String, String],
  stdin? : @process.ProcessInput,
  stdout? : @process.ProcessOutput,
  stderr? : @process.ProcessOutput,
  cwd? : StringView,
  startup_timeout_ms~ : Int32 = 5000,
) -> Sidecar {
  let tokens = os_random_bytes(TOKEN_LEN * 2)
  let client_token = tokens[:TOKEN_LEN]
  let server_token = tokens[TOKEN_LEN:]
  let token_hex = bytes_to_hex(tokens[:])

  let listener = @socket.TcpServer(@socket.Addr::parse("127.0.0.1:0"))
  let port = listener.local_addr().port
  let env_map = build_env_map(extra_env, port, token_hex)

  let proc = {
    errdefer listener.close()
    @process.spawn_orphan(
      executable_path,
      [],
      extra_env=env_map,
      inherit_env=true,
      stdin?,
      stdout?,
      stderr?,
      cwd?,
    )
  }

  let conn = {
    defer listener.close()
    errdefer @async.protect_from_cancel(() => {
      let _ = @async.with_timeout_opt(2000, () => proc.wait()) catch {
        _ => None
      }
      proc.close()
    })
    accept_handshake(listener, client_token, server_token, startup_timeout_ms)
  }

  { conn, child: Orphan(proc), closed: false, orphan_exit: None, }
}

///|
/// Resolve `plugin` for the current host `Platform` and open it as a
/// standalone sidecar process.
pub async fn[T : Plugin] open(
  plugin : T,
  extra_env? : Map[String, String],
  stdin? : @process.ProcessInput,
  stdout? : @process.ProcessOutput,
  stderr? : @process.ProcessOutput,
  cwd? : StringView,
  startup_timeout_ms~ : Int32 = 5000,
) -> Sidecar {
  let platform = host_platform()
  let path = plugin.resolve(platform)
  open_path(
    path,
    extra_env?,
    stdin?,
    stdout?,
    stderr?,
    cwd?,
    startup_timeout_ms~,
  )
}
