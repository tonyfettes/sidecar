///|
fn host_echo_binary() -> String {
  match @async.platform {
    Windows => "examples/echo_sidecar/zig-out/bin/echo-sidecar.exe"
    _ => "examples/echo_sidecar/zig-out/bin/echo-sidecar"
  }
}

///|
fn encode_req(op : Byte, body : BytesView) -> Bytes {
  let len = body.length()
  let buf = @buffer.Buffer(capacity=3 + len)
  buf.write_byte(op)
  buf.write_byte((len & 0xFF).to_byte())
  buf.write_byte(((len >> 8) & 0xFF).to_byte())
  buf.write_bytesview(body)
  buf.to_bytes()
}

///|
async fn read_echo_reply(tcp : @socket.Tcp) -> Bytes {
  let hdr = tcp.read_exactly(2)
  guard hdr[:] is [u16le(len)] else { fail("expected 2-byte length header") }
  let n = len.reinterpret_as_int()
  if n == 0 {
    b""
  } else {
    tcp.read_exactly(n)
  }
}

///|
priv struct BytesPlugin {
  bytes : Bytes
}

///|
impl @sidecar.Plugin for BytesPlugin with fn resolve(self, platform) {
  let filename = if platform.os == "windows" {
    "echo-custom.exe"
  } else {
    "echo-custom"
  }
  @sidecar.materialize_bytes(name="echo-custom", filename~, self.bytes[:])
}

///|
async test "sidecar Bundle spawn, raw TCP echo, streaming, env hygiene, and EOF close" {
  @async.with_task_group(group => {
    let sc = @sidecar.spawn(group, echo_bundle)
    defer sc.close()
    let tcp = sc.tcp()

    // 1. Echo over raw TCP
    tcp.write(encode_req(b'\x01', b"hello raw tcp"[:])[:])
    let reply = read_echo_reply(tcp)
    inspect(@utf8.decode_lossy(reply[:]), content="hello raw tcp")

    // Empty echo
    tcp.write(encode_req(b'\x01', b""[:])[:])
    let empty = read_echo_reply(tcp)
    inspect(empty.length(), content="0")

    // 2. Streaming newline-delimited messages over raw TCP
    tcp.write(encode_req(b'\x02', b"\x03"[:])[:])
    let lines : Array[String] = []
    for _ in 0..<3 {
      guard tcp.read_until(b"\n"[:]) is Some(line) else {
        fail("expected stream line")
      }
      lines.push(@utf8.decode_lossy(line[:]))
    }
    debug_inspect(
      lines,
      content=(
        #|["tick-0", "tick-1", "tick-2"]
      ),
    )

    // 3. SIDECAR_PORT and SIDECAR_TOKEN were unset inside child process
    tcp.write(encode_req(b'\x04', b""[:])[:])
    guard tcp.read_until(b"\n"[:]) is Some(env_status) else {
      fail("expected env status")
    }
    inspect(@utf8.decode_lossy(env_status[:]), content="clean")

    // 4. Closing TCP signals EOF and exits cleanly with status 0
    sc.close()
    inspect(sc.wait(), content="0")
  })
}

///|
async test "sidecar process isolation and voluntary exit code" {
  @async.with_task_group(group => {
    let sc1 = @sidecar.spawn(group, echo_bundle)
    defer sc1.close()
    let sc2 = @sidecar.spawn(group, echo_bundle)
    defer sc2.close()

    inspect(sc1.pid() != sc2.pid(), content="true")

    sc1.tcp().write(encode_req(b'\x01', b"proc-1"[:])[:])
    sc2.tcp().write(encode_req(b'\x01', b"proc-2"[:])[:])
    inspect(@utf8.decode_lossy(read_echo_reply(sc1.tcp())[:]), content="proc-1")
    inspect(@utf8.decode_lossy(read_echo_reply(sc2.tcp())[:]), content="proc-2")

    // Request sc1 to flush "bye\n" and exit with code 42
    sc1.tcp().write(encode_req(b'\x03', b"\x2a"[:])[:])
    guard sc1.tcp().read_until(b"\n"[:]) is Some(bye) else {
      fail("expected bye line")
    }
    inspect(@utf8.decode_lossy(bye[:]), content="bye")
    inspect(sc1.tcp().peek() is None, content="true")
    inspect(sc1.wait(), content="42")
  })
}

///|
async test "sidecar open_path, custom Plugin with materialize_bytes, and env_override" {
  let host_bin = host_echo_binary()

  // 1. Standalone open_path without TaskGroup
  let sc = @sidecar.open_path(host_bin)
  defer sc.close()
  sc.tcp().write(encode_req(b'\x01', b"standalone"[:])[:])
  inspect(
    @utf8.decode_lossy(read_echo_reply(sc.tcp())[:]),
    content="standalone",
  )
  sc.close()
  inspect(sc.wait(), content="0")

  // 2. Custom Plugin using materialize_bytes
  let raw_bin = @fs.read_binary(host_bin)
  @async.with_task_group(group => {
    let sc2 = @sidecar.spawn(group, BytesPlugin::{ bytes: raw_bin, })
    defer sc2.close()
    sc2.tcp().write(encode_req(b'\x01', b"materialized"[:])[:])
    inspect(
      @utf8.decode_lossy(read_echo_reply(sc2.tcp())[:]),
      content="materialized",
    )
  })

  // 3. Bundle env_override escape hatch & UnsupportedPlatform error
  let empty_bundle = @sidecar.Bundle(
    name="empty-test",
    artifacts=Map([]),
    env_override="SIDECAR_TEST_OVERRIDE_BIN",
  )
  @async.with_task_group(group => {
    let missing = try {
      let s = @sidecar.spawn(group, empty_bundle)
      s.close()
      "unexpected-ok"
    } catch {
      @sidecar.UnsupportedPlatform(_) => "unsupported"
      other => "other: \{other}"
    }
    inspect(missing, content="unsupported")

    @env.set_env_var("SIDECAR_TEST_OVERRIDE_BIN", host_bin)
    defer @env.unset_env_var("SIDECAR_TEST_OVERRIDE_BIN")
    let s = @sidecar.spawn(group, empty_bundle)
    defer s.close()
    s.tcp().write(encode_req(b'\x01', b"override-ok"[:])[:])
    inspect(
      @utf8.decode_lossy(read_echo_reply(s.tcp())[:]),
      content="override-ok",
    )
  })
}
