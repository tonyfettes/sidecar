///|
/// A native plugin that produces shared-library bytes for the target
/// `ServerInfo` reported by the sidecar host during handshake.
pub(open) trait Plugin {
  fn emit(Self, ServerInfo) -> Bytes raise
}

///|
priv enum ChildHandle {
  Managed(@process.Process)
  Orphan(@process.OrphanProcess)
}

///|
struct Sidecar {
  info : ServerInfo
  conn : @socket.Tcp
  child : ChildHandle
  write_mutex : @async.Mutex
  read_mutex : @async.Mutex
  mut closed : Bool
  mut orphan_exit : Int32?
}

///|
/// Return platform and capability metadata reported by the sidecar server.
pub fn Sidecar::info(self : Sidecar) -> ServerInfo {
  self.info
}

///|
/// Return the OS process ID of the sidecar server.
pub fn Sidecar::pid(self : Sidecar) -> Int32 {
  match self.child {
    Managed(proc) => proc.pid
    Orphan(proc) => proc.pid
  }
}

///|
async fn resolve_executable() -> String {
  match @env.get_env_vars().get("SIDECAR_SERVER") {
    Some(p) if !p.is_empty() => p
    _ => materialize_embedded_server()
  }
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
async fn read_frame(conn : @socket.Tcp, max_frame_size : UInt32) -> Frame {
  let raw_hdr = conn.read_exactly(HEADER_LEN)
  let hdr = decode_header(raw_hdr[:])
  if hdr.length > max_frame_size {
    raise FrameTooLarge(length=hdr.length, max=max_frame_size)
  }
  let payload = if hdr.length > 0U {
    conn.read_exactly(hdr.length.reinterpret_as_int())
  } else {
    b""
  }
  { header: hdr, payload, }
}

///|
async fn accept_handshake(
  listener : @socket.TcpServer,
  expected_token : Bytes,
  startup_timeout_ms : Int32,
) -> (@socket.Tcp, ServerInfo) {
  @async.with_timeout(startup_timeout_ms, () => {
    let conn = listener.accept()
    errdefer conn.close()
    let frame = read_frame(conn, DEFAULT_MAX_FRAME_SIZE)
    if frame.header.op != Hello {
      raise MalformedFrame
    }
    let hello = decode_hello(frame.payload[:])
    if hello.token != expected_token {
      raise AuthFailed
    }
    if hello.info.abi_version != ABI_VERSION {
      raise UnsupportedAbiVersion(
        expected=ABI_VERSION,
        actual=hello.info.abi_version,
      )
    }
    (conn, hello.info)
  })
}

///|
async fn perform_load(
  conn : @socket.Tcp,
  info : ServerInfo,
  library_path : String,
  startup_timeout_ms : Int32,
) -> Unit {
  let path_bytes = @utf8.encode(library_path)
  let path_len = path_bytes.length().reinterpret_as_uint()
  if path_len > info.max_frame_size {
    raise FrameTooLarge(length=path_len, max=info.max_frame_size)
  }
  let wire = encode_frame(Load, path_bytes[:])
  @async.with_timeout(startup_timeout_ms, () => {
    conn.write(wire[:])
    let resp = read_frame(conn, info.max_frame_size)
    match resp.header.op {
      Loaded => ()
      Error => raise decode_error(resp.payload[:])
      _ => raise MalformedFrame
    }
  })
}

///|
async fn materialize_plugin_bytes(
  info : ServerInfo,
  bytes : BytesView,
) -> String {
  let hash = sha256_hex(bytes)
  let filename = "\{short_hash(hash)}.\{info.lib_ext}"
  materialize_cached(
    name="libs",
    filename~,
    cache_key=hash,
    bytes,
    gzip=false,
    executable=false,
  )
}

///|
async fn spawn_with_resolver(
  group : @async.TaskGroup,
  resolve_path : async (ServerInfo) -> String,
  extra_env : Map[String, String]?,
  startup_timeout_ms : Int32,
  shutdown_timeout_ms : Int32,
) -> Sidecar {
  let exe = resolve_executable()
  let (expected_token, token_hex) = generate_token()

  let listener = @socket.TcpServer(@socket.Addr::parse("127.0.0.1:0"))
  let port = listener.local_addr().port
  let env_map = build_env_map(extra_env, port, token_hex)

  let child = @process.spawn(
    group,
    exe,
    [],
    extra_env=env_map,
    inherit_env=true,
    cancel_handler=@process.graceful_cancel(timeout=shutdown_timeout_ms),
    no_wait=true,
  )

  let (conn, info) = {
    defer listener.close()
    errdefer child.cancel()
    let (conn, info) = accept_handshake(
      listener, expected_token, startup_timeout_ms,
    )
    errdefer conn.close()
    let library_path = resolve_path(info)
    perform_load(conn, info, library_path, startup_timeout_ms)
    (conn, info)
  }

  let sidecar : Sidecar = {
    info,
    conn,
    child: Managed(child),
    write_mutex: @async.Mutex(),
    read_mutex: @async.Mutex(),
    closed: false,
    orphan_exit: None,
  }
  group.add_defer(() => sidecar.close())
  sidecar
}

///|
async fn open_with_resolver(
  resolve_path : async (ServerInfo) -> String,
  extra_env : Map[String, String]?,
  startup_timeout_ms : Int32,
) -> Sidecar {
  let exe = resolve_executable()
  let (expected_token, token_hex) = generate_token()

  let listener = @socket.TcpServer(@socket.Addr::parse("127.0.0.1:0"))
  let port = listener.local_addr().port
  let env_map = build_env_map(extra_env, port, token_hex)

  let proc = {
    errdefer listener.close()
    @process.spawn_orphan(exe, [], extra_env=env_map, inherit_env=true)
  }

  let (conn, info) = {
    defer listener.close()
    errdefer @async.protect_from_cancel(() => {
      let _ = @async.with_timeout_opt(2000, () => proc.wait()) catch {
        _ => None
      }
      proc.close()
    })
    let (conn, info) = accept_handshake(
      listener, expected_token, startup_timeout_ms,
    )
    errdefer conn.close()
    let library_path = resolve_path(info)
    perform_load(conn, info, library_path, startup_timeout_ms)
    (conn, info)
  }

  {
    info,
    conn,
    child: Orphan(proc),
    write_mutex: @async.Mutex(),
    read_mutex: @async.Mutex(),
    closed: false,
    orphan_exit: None,
  }
}

///|
/// Spawn an isolated sidecar process managed by `group` and load `plugin` into
/// it. `Plugin::emit` receives the server's `ServerInfo`, its emitted shared
/// library bytes are cached by SHA-256 on disk, and the returned `Sidecar` is
/// ready for `send`/`recv` communication.
pub async fn[T : Plugin] spawn(
  group : @async.TaskGroup,
  plugin : T,
  extra_env? : Map[String, String],
  startup_timeout_ms~ : Int32 = 5000,
  shutdown_timeout_ms~ : Int32 = 2000,
) -> Sidecar {
  spawn_with_resolver(
    group,
    info => {
      let bytes = plugin.emit(info)
      materialize_plugin_bytes(info, bytes[:])
    },
    extra_env,
    startup_timeout_ms,
    shutdown_timeout_ms,
  )
}

///|
/// Spawn an isolated sidecar process managed by `group` and load the shared
/// library at `library_path` directly from disk.
pub async fn spawn_path(
  group : @async.TaskGroup,
  library_path : String,
  extra_env? : Map[String, String],
  startup_timeout_ms~ : Int32 = 5000,
  shutdown_timeout_ms~ : Int32 = 2000,
) -> Sidecar {
  spawn_with_resolver(
    group,
    _ => library_path,
    extra_env,
    startup_timeout_ms,
    shutdown_timeout_ms,
  )
}

///|
/// Open a standalone isolated sidecar process not tied to a `@async.TaskGroup`
/// and load `plugin` into it. The caller is responsible for calling
/// `sidecar.close()` and `sidecar.wait()`.
pub async fn[T : Plugin] open(
  plugin : T,
  extra_env? : Map[String, String],
  startup_timeout_ms~ : Int32 = 5000,
) -> Sidecar {
  open_with_resolver(
    info => {
      let bytes = plugin.emit(info)
      materialize_plugin_bytes(info, bytes[:])
    },
    extra_env,
    startup_timeout_ms,
  )
}

///|
/// Open a standalone isolated sidecar process not tied to a `@async.TaskGroup`
/// and load the shared library at `library_path` directly from disk.
pub async fn open_path(
  library_path : String,
  extra_env? : Map[String, String],
  startup_timeout_ms~ : Int32 = 5000,
) -> Sidecar {
  open_with_resolver(_ => library_path, extra_env, startup_timeout_ms)
}

///|
/// Send one complete `DATA` message frame to the plugin.
pub async fn Sidecar::send(self : Sidecar, data : BytesView) -> Unit {
  if self.closed {
    raise ConnectionClosed
  }
  let len = data.length().reinterpret_as_uint()
  if len > self.info.max_frame_size {
    raise FrameTooLarge(length=len, max=self.info.max_frame_size)
  }
  let wire = encode_frame(Data, data)
  self.write_mutex.acquire()
  defer self.write_mutex.release()
  if self.closed {
    raise ConnectionClosed
  }
  self.conn.write(wire[:])
}

///|
/// Receive the next complete `DATA` message frame from the plugin.
///
/// Returns `None` when the plugin exits or closes the connection cleanly at a
/// frame boundary. Cancellation while waiting for the next frame does not
/// corrupt the underlying TCP stream.
pub async fn Sidecar::recv(self : Sidecar) -> Bytes? {
  if self.closed {
    return None
  }
  self.read_mutex.acquire()
  defer self.read_mutex.release()
  if self.closed {
    return None
  }
  match self.conn.peek() {
    None => {
      self.closed = true
      return None
    }
    Some(_) => ()
  }
  let frame = @async.protect_from_cancel(() => {
    read_frame(self.conn, self.info.max_frame_size)
  })
  match frame.header.op {
    Data => Some(frame.payload)
    Error => {
      self.closed = true
      raise decode_error(frame.payload[:])
    }
    _ => {
      self.closed = true
      raise MalformedFrame
    }
  }
}

///|
/// Synchronously close the TCP transport, signaling EOF to the plugin's
/// `api->recv`. Safe to use with `defer sidecar.close()`.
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
