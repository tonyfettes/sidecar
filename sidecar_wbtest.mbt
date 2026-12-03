///|
async test "accept_handshake rejects rogue client and completes mutual auth" {
  let tokens = os_random_bytes(TOKEN_LEN * 2)
  let client_token = tokens[:TOKEN_LEN]
  let server_token = tokens[TOKEN_LEN:]

  let listener = @socket.TcpServer(@socket.Addr::parse("127.0.0.1:0"))
  defer listener.close()
  let addr = listener.local_addr()

  @async.with_task_group(group => {
    // 1. Rogue local connection sends 32 wrong bytes
    group.spawn_bg(() => {
      let rogue = @socket.Tcp::connect(addr)
      defer rogue.close()
      rogue.write(Bytes::make(TOKEN_LEN, b'\x42')[:])
      // Host should close the rogue connection without sending server_token
      inspect(rogue.peek() is None, content="true")
    })

    // 2. Legitimate child connects shortly after, sends client_token, verifies server_token
    group.spawn_bg(() => {
      @async.sleep(15)
      let leg = @socket.Tcp::connect(addr)
      defer leg.close()
      leg.write(client_token)
      let got_server = leg.read_exactly(TOKEN_LEN)
      inspect(ct_equal(got_server[:], server_token), content="true")
      leg.write(b"ping"[:])
    })

    let conn = accept_handshake(listener, client_token, server_token, 2000)
    defer conn.close()
    let msg = conn.read_exactly(4)
    inspect(msg == b"ping", content="true")
  })
}
