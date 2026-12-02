///|
fn example_plugin_path() -> String {
  match @async.platform {
    Windows => "server/zig-out/lib/echo_plugin.dll"
    MacOS => "server/zig-out/lib/libecho_plugin.dylib"
    _ => "server/zig-out/lib/libecho_plugin.so"
  }
}

///|
fn u32le_bytes(v : UInt32) -> Bytes {
  let b = @buffer.Buffer(capacity=4)
  b.write_byte((v & 0xFFU).to_byte())
  b.write_byte(((v >> 8) & 0xFFU).to_byte())
  b.write_byte(((v >> 16) & 0xFFU).to_byte())
  b.write_byte(((v >> 24) & 0xFFU).to_byte())
  b.to_bytes()
}

///|
fn tagged(tag : Byte, body : BytesView) -> Bytes {
  let b = @buffer.Buffer(capacity=1 + body.length())
  b.write_byte(tag)
  b.write_bytesview(body)
  b.to_bytes()
}

///|
priv struct RawPlugin {
  bytes : Bytes
}

///|
impl @sidecar.Plugin for RawPlugin with fn emit(self, _info) {
  self.bytes
}

///|
priv struct GzipPlugin {
  gz_bytes : Bytes
}

///|
impl @sidecar.Plugin for GzipPlugin with fn emit(self, _info) {
  @gzip.decompress(self.gz_bytes[:])
}

///|
async test "sidecar echo, add_u32, streaming, socket handle, and EOF close" {
  @async.with_task_group(group => {
    let sidecar = @sidecar.spawn_path(group, example_plugin_path())
    defer sidecar.close()

    inspect(sidecar.info().abi_version, content="2")

    // 1. Echo
    sidecar.send(tagged(b'\x01', b"hello sidecar"[:])[:])
    guard sidecar.recv() is Some(out) else { fail("expected echo reply") }
    inspect(@utf8.decode_lossy(out[:]), content="hello sidecar")

    // Empty 0-byte frame round-trip
    sidecar.send(b""[:])
    guard sidecar.recv() is Some(empty_out) else {
      fail("expected empty reply")
    }
    inspect(empty_out.length(), content="0")

    // 2. add_u32 success & user-space error
    let add_arg = @buffer.Buffer(capacity=9)
    add_arg.write_byte(b'\x02')
    add_arg.write_bytesview(u32le_bytes(17U))
    add_arg.write_bytesview(u32le_bytes(25U))
    sidecar.send(add_arg.to_bytes()[:])
    guard sidecar.recv() is Some(sum_bytes) else { fail("expected sum reply") }
    guard sum_bytes[:] is [b'\x00', u32le(sum)] else {
      fail("expected ok tag + u32le sum")
    }
    inspect(sum, content="42")

    sidecar.send(tagged(b'\x02', b"bad"[:])[:])
    guard sidecar.recv() is Some(err_bytes) else { fail("expected err reply") }
    guard err_bytes[:] is [b'\x01', .. err_msg] else {
      fail("expected user-space error tag")
    }
    inspect(@utf8.decode_lossy(err_msg), content="add_u32 expects 8 bytes")

    // 3. 1-to-N streaming / unsolicited push frames
    sidecar.send(tagged(b'\x03', u32le_bytes(3U)[:])[:])
    let ticks : Array[String] = []
    for _ in 0..<3 {
      guard sidecar.recv() is Some(msg) else { fail("expected stream item") }
      ticks.push(@utf8.decode_lossy(msg[:]))
    }
    debug_inspect(
      ticks,
      content=(
        #|["tick-0", "tick-1", "tick-2"]
      ),
    )

    // 4. Read-only pollable socket handle exposed on api->socket
    sidecar.send(b"\x06"[:])
    guard sidecar.recv() is Some(sock_msg) else {
      fail("expected socket reply")
    }
    inspect(@utf8.decode_lossy(sock_msg[:]), content="socket-ok")

    // 5. Closing TCP signals EOF to plugin and exits cleanly with code 0
    sidecar.close()
    inspect(sidecar.wait(), content="0")
  })
}

///|
async test "sidecar plugin recv timeout_ms and voluntary exit code" {
  @async.with_task_group(group => {
    let sidecar = @sidecar.spawn_path(group, example_plugin_path())
    defer sidecar.close()

    // 1. Plugin waits 25ms with no follow-up -> WOULD_BLOCK
    sidecar.send(tagged(b'\x04', u32le_bytes(25U)[:])[:])
    guard sidecar.recv() is Some(r1) else { fail("expected would-block reply") }
    inspect(@utf8.decode_lossy(r1[:]), content="would-block")

    // 2. Plugin waits 500ms and client sends follow-up immediately -> received
    sidecar.send(tagged(b'\x04', u32le_bytes(500U)[:])[:])
    sidecar.send(b"arrived-in-time"[:])
    guard sidecar.recv() is Some(r2) else { fail("expected echoed reply") }
    inspect(@utf8.decode_lossy(r2[:]), content="arrived-in-time")

    // 3. Plugin flushes final message and exits voluntarily with status 42
    sidecar.send(tagged(b'\x05', u32le_bytes(42U)[:])[:])
    guard sidecar.recv() is Some(bye) else { fail("expected bye message") }
    inspect(@utf8.decode_lossy(bye[:]), content="bye")
    inspect(sidecar.recv() is None, content="true")
    inspect(sidecar.wait(), content="42")
  })
}

///|
async test "sidecar Plugin trait with spawn, standalone open, and recv timeout safety" {
  let raw_lib = @fs.read_binary(example_plugin_path())
  let gz_lib = @gzip.compress(raw_lib[:])

  // 1. Managed spawn via Plugin trait (raw bytes) + process isolation check
  @async.with_task_group(group => {
    let sc1 = @sidecar.spawn(group, RawPlugin::{ bytes: raw_lib, })
    defer sc1.close()
    let sc2 = @sidecar.spawn(group, GzipPlugin::{ gz_bytes: gz_lib, })
    defer sc2.close()

    inspect(sc1.pid() != sc2.pid(), content="true")

    sc1.send(tagged(b'\x01', b"from-1"[:])[:])
    sc2.send(tagged(b'\x01', b"from-2"[:])[:])
    guard sc1.recv() is Some(m1) else { fail("expected reply from sc1") }
    guard sc2.recv() is Some(m2) else { fail("expected reply from sc2") }
    inspect(@utf8.decode_lossy(m1[:]), content="from-1")
    inspect(@utf8.decode_lossy(m2[:]), content="from-2")
  })

  // 2. Standalone open via Plugin trait + client recv timeout cancellation safety
  let sc = @sidecar.open(GzipPlugin::{ gz_bytes: gz_lib, })
  defer sc.close()

  // Timing out while waiting for a message must not corrupt the TCP stream
  let timed_out = @async.with_timeout_opt(20, () => sc.recv())
  inspect(timed_out is None, content="true")

  sc.send(tagged(b'\x01', b"after-timeout"[:])[:])
  guard sc.recv() is Some(after) else { fail("expected reply after timeout") }
  inspect(@utf8.decode_lossy(after[:]), content="after-timeout")

  sc.close()
  inspect(sc.wait(), content="0")
}

///|
async test "sidecar missing library raises LoadFailed" {
  @async.with_task_group(group => {
    let res = try {
      let sc = @sidecar.spawn_path(group, "/nonexistent/path/no_such_plugin.so")
      sc.close()
      "unexpected-ok"
    } catch {
      @sidecar.LoadFailed(_) => "load-failed"
      other => "other: \{other}"
    }
    inspect(res, content="load-failed")
  })
}
