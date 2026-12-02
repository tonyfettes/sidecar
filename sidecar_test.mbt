///|
fn example_plugin_path(info : @sidecar.ServerInfo) -> String {
  match info.os {
    "windows" => "server/zig-out/lib/echo_plugin.dll"
    "macos" => "server/zig-out/lib/libecho_plugin.dylib"
    _ => "server/zig-out/lib/libecho_plugin.so"
  }
}

///|
fn u32le_bytes(v : UInt) -> Bytes {
  let b = @buffer.Buffer(capacity=4)
  b.write_byte((v & 0xFFU).to_byte())
  b.write_byte(((v >> 8) & 0xFFU).to_byte())
  b.write_byte(((v >> 16) & 0xFFU).to_byte())
  b.write_byte(((v >> 24) & 0xFFU).to_byte())
  b.to_bytes()
}

///|
async test "sidecar echo, add_u32, error, unload, and EOF close" {
  @async.with_task_group(group => {
    let sidecar = @sidecar.spawn(group)
    defer sidecar.close()

    inspect(sidecar.info().abi_version, content="1")
    let lib_path = example_plugin_path(sidecar.info())
    let library = sidecar.load_path(lib_path)

    // 1. echo (write_out)
    let echo_fn = library.find("echo")
    let out = echo_fn.call(b"hello sidecar"[:])
    inspect(@utf8.decode_lossy(out[:]), content="hello sidecar")

    // Empty input / empty output
    let empty_out = echo_fn.call(b""[:])
    inspect(empty_out.length(), content="0")

    // 2. add_u32 (reserve + commit zero-copy with user-space ok/err tag)
    let add_fn = library.find("add_u32")
    let arg_buf = @buffer.Buffer(capacity=8)
    arg_buf.write_bytesview(u32le_bytes(17U))
    arg_buf.write_bytesview(u32le_bytes(25U))
    let sum_bytes = add_fn.call(arg_buf.to_bytes()[:])
    guard sum_bytes[:] is [b'\x00', u32le(sum)] else {
      fail("expected ok tag + u32le sum")
    }
    inspect(sum, content="42")

    // 3. User-space error encoding + api->reset discarding partial output
    let reset_fn = library.find("partial_then_reset")
    let reset_out = reset_fn.call(b"boom"[:])
    guard reset_out[:] is [b'\x01', .. err_msg] else {
      fail("expected user-space error tag")
    }
    inspect(@utf8.decode_lossy(err_msg), content="user error: boom")

    // 4. Missing or non-exported (e.g. libc) symbols raise typed SymbolNotFound
    let missing_sym = try {
      let _ = library.find("does_not_exist")
      "unexpected ok"
    } catch {
      @sidecar.SymbolNotFound(sym) => "missing:\{sym}"
      other => "other: \{other}"
    }
    inspect(missing_sym, content="missing:does_not_exist")
    let libc_sym = try {
      let _ = library.find("free")
      "unexpected ok"
    } catch {
      @sidecar.SymbolNotFound(sym) => "missing:\{sym}"
      other => "other: \{other}"
    }
    inspect(libc_sym, content="missing:free")

    // 5. Unload invalidates both existing function handles and future finds
    library.unload()
    let after_unload = try {
      let _ = echo_fn.call(b"x"[:])
      "unexpected ok"
    } catch {
      @sidecar.InvalidFunction => "invalid-function"
      other => "other: \{other}"
    }
    inspect(after_unload, content="invalid-function")
    let find_after_unload = try {
      let _ = library.find("echo")
      "unexpected ok"
    } catch {
      @sidecar.LibraryUnloaded => "unloaded"
      other => "other: \{other}"
    }
    inspect(find_after_unload, content="unloaded")

    // 6. Closing the TCP transport triggers clean exit (code 0)
    sidecar.close()
    inspect(sidecar.wait(), content="0")
  })
}

///|
async test "sidecar concurrent out-of-order calls" {
  @async.with_task_group(group => {
    let sidecar = @sidecar.spawn(group)
    defer sidecar.close()

    let library = sidecar.load_path(example_plugin_path(sidecar.info()))
    let slow_fn = library.find("slow_echo")
    let completion_order : Array[String] = []

    let slow_input = {
      let b = @buffer.Buffer(capacity=16)
      b.write_bytesview(u32le_bytes(120U))
      b.write_bytesview(b"slow")
      b.to_bytes()
    }
    let fast_input = {
      let b = @buffer.Buffer(capacity=16)
      b.write_bytesview(u32le_bytes(10U))
      b.write_bytesview(b"fast")
      b.to_bytes()
    }

    @async.with_task_group(inner => {
      inner.spawn_bg(() => {
        let res = slow_fn.call(slow_input[:])
        completion_order.push(@utf8.decode_lossy(res[:]))
      })
      inner.spawn_bg(() => {
        let res = slow_fn.call(fast_input[:])
        completion_order.push(@utf8.decode_lossy(res[:]))
      })
    })

    // Fast call finishes before slow call, proving concurrent worker dispatch & req_id multiplexing
    debug_inspect(
      completion_order,
      content=(
        #|["fast", "slow"]
      ),
    )
  })
}

///|
async test "sidecar standalone open without TaskGroup and timeout cancellation" {
  let sidecar = @sidecar.open()
  defer sidecar.close()

  let library = sidecar.load_path(example_plugin_path(sidecar.info()))
  let echo_fn = library.find("echo")
  let slow_fn = library.find("slow_echo")

  let res = echo_fn.call(b"standalone"[:])
  inspect(@utf8.decode_lossy(res[:]), content="standalone")

  // Cancelling a slow call via timeout must NOT corrupt the TCP stream for later calls
  let slow_input = {
    let b = @buffer.Buffer(capacity=16)
    b.write_bytesview(u32le_bytes(150U))
    b.write_bytesview(b"late")
    b.to_bytes()
  }
  let timed_out = @async.with_timeout_opt(20, () => slow_fn.call(slow_input[:]))
  inspect(timed_out is None, content="true")

  // Subsequent call on the same connection still works cleanly
  let res2 = echo_fn.call(b"after-timeout"[:])
  inspect(@utf8.decode_lossy(res2[:]), content="after-timeout")

  sidecar.close()
  inspect(sidecar.wait(), content="0")
}

///|
async test "sidecar load_bytes with raw and gzipped shared library" {
  @async.with_task_group(group => {
    let sidecar = @sidecar.spawn(group)
    defer sidecar.close()

    let raw_lib = @fs.read_binary(example_plugin_path(sidecar.info()))
    let gz_lib = @gzip.compress(raw_lib[:])

    // 1. Load from raw bytes (anonymous / content-addressed)
    let lib1 = sidecar.load_bytes(raw_lib[:])
    let echo1 = lib1.find("echo")
    inspect(
      @utf8.decode_lossy(echo1.call(b"raw-bytes"[:])[:]),
      content="raw-bytes",
    )
    lib1.unload()

    // 2. Load from gzip-compressed bytes (and verify cache hit)
    let lib2 = sidecar.load_bytes(gz_lib[:], gzip=true)
    let echo2 = lib2.find("echo")
    inspect(
      @utf8.decode_lossy(echo2.call(b"gzip-bytes"[:])[:]),
      content="gzip-bytes",
    )
    lib2.unload()

    let lib3 = sidecar.load_bytes(gz_lib[:], gzip=true)
    let echo3 = lib3.find("echo")
    inspect(
      @utf8.decode_lossy(echo3.call(b"cached-gzip"[:])[:]),
      content="cached-gzip",
    )
    lib3.unload()
  })
}
