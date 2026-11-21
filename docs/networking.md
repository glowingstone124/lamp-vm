# Networking and Wget Notes

This document records the current host Ethernet backend, guest TCP path, and BusyBox networking setup.

## Host Device Model

The host-side Ethernet device lives under `src/io_devices/ether/`.

- `ether.c` owns the MMIO-facing device state.
- `ether_nat.c` is the default user-mode NAT backend.
- `ether_null.c` and `ether_udp.c` provide alternate backends.
- `ether_backend.h` is the backend interface.

The device is exposed as PCI function `00:01.0` (`1DB7:1000`, Ethernet class)
with a 4 KiB memory BAR. The guest enumerator assigns BAR0 at boot and enables
bus mastering plus MSI. The old fixed `0x00750000` MMIO window remains as a
compatibility alias for older guest images.

RX is pumped when the VM poll hook runs, immediately after a guest TX frame is
handed to the backend (`ETHER_OFF_TX_LEN`), or when the guest reads
`ETHER_OFF_RX_LEN`/`ETHER_OFF_STATUS`. Once a frame has been DMA-written into
the guest buffer, the PCI function raises MSI; if MSI has not been enabled it
uses the legacy INTA route. The guest keeps one delivered frame pending until
the network stack consumes it, providing backpressure to the host-side queue.
All `ether_reg_*`, `ether_poll`, and `ether_shutdown` paths serialize under
`vm_shared_lock(vm)` so multi-core guest MMIO access and host DMA/poll cycles
stay consistent without lock-order inversions against IOMMU translation.

Debug logging is off by default. Set `LAMP_NET_TRACE=1` to trace NAT and Ethernet packet movement:

```bash
LAMP_NET_TRACE=1 ./build-release/lampvm --bin ./bios/boot.bin --serial-stdin
```

Normal host runtime logging is also disabled by default. Set `LAMP_VM_LOG=1`
when startup, device-registration, or VNC lifecycle messages are needed.

## NAT Topology

The NAT backend exposes a small SLIRP-like network:

- guest IP: `10.0.2.15`
- gateway and host loopback alias: `10.0.2.2`
- DNS alias: `10.0.2.3`
- netmask: `255.255.255.0`

The backend supports:

- ARP replies for gateway/DNS IPs
- ICMP echo replies
- UDP forwarding and loopback host-to-guest forwarding
- TCP connect-forward and loopback host-to-guest passive-open forwarding with a userspace TCP shim
- DNS forwarding (UDP and TCP port 53) to `LAMP_NET_DNS` (`ip` or `ip:port`), auto-detected from `/etc/resolv.conf` when unset (fallback `8.8.8.8:53`)
- Loopback port forwarding via `LAMP_NET_FORWARD=tcp:<host_port>:<guest_port>,udp:<host_port>:<guest_port>`

`10.0.2.2` maps to host `127.0.0.1`, so local test servers can be reached from the guest without privileged host networking:

```bash
python3 -m http.server 8080 --bind 127.0.0.1
```

Guest test:

```text
wget http://10.0.2.2:8080/index.html
cat index.html
nslookup example.com 10.0.2.3
```

## TCP and Kernel Stack Notes

The TCP/IP stack supports both client and server workloads such as `ping`, `nc` (client and `-l` listen modes), `nslookup`, and BusyBox `wget`.

Guest IPv4 receive paths share common validation for Ethernet type, IPv4 header length,
destination address, header checksum, and fragmentation. Fragment reassembly is not
implemented, so fragmented IPv4 packets are dropped.

Important design points:

- NAT and UDP-tunnel backends retain up to 16 pending RX frames. The guest-facing
  MMIO device still presents one frame at a time through
  `ether_state_t.rx_len/rx_lo`, preserving the existing ABI while absorbing
  short host-side bursts.
- Both host NAT and guest TCP support active/passive open, MSS negotiation,
  retransmission, half-close (`shutdown`), zero-window probing/recovery, and
  unknown-flow `RST` generation.
- When the receiver advertises a zero window with data still unacknowledged,
  the sender probes with one byte without consuming its retransmission budget.
  Once the window opens, retransmission resumes up to the advertised window.
  NAT sends a window update when the host socket becomes writable, even while
  data sent in the opposite direction is still awaiting an ACK.
- The NAT backend avoids emitting pure ACK-only frames when doing so would
  crowd out payload frames, and reclaims finished or idle-expired TCP flow slots
  when the 32-slot table fills.
- The guest stack allocates up to 24 concurrent sockets (`NET_MAX_SOCKETS`) with
  8 KiB per-direction TCP ring buffers (`NET_TCP_BUFFER`), recycles closed
  `TIME_WAIT` slots when the socket table is full, and coalesces window-update
  ACKs during small/1-byte `read()` loops (such as BusyBox `wget` header parsing).
- The guest TCP receive path strictly respects the caller's requested read length,
  and advances `rcv_nxt` across combined payload+`FIN` segments so the next read
  returns EOF cleanly.
- `poll()` and `select()` surface `POLLERR` / exceptional conditions on socket
  errors (e.g., `RST`) and wake promptly on incoming frames without starving
  sockets when `stdin` is polled alongside them.

The stack still omits TCP congestion control, window scaling, SACK, and IPv4
fragment reassembly.

## Socket Semantics

The guest socket layer currently supports:

- TCP client and listening sockets through `socket`, `bind`, `listen`, `accept`,
  `connect`, `read`/`write`, `send`/`recv`, `shutdown`, `poll`/`select`,
  `getsockopt`/`setsockopt`, `getsockname`/`getpeername`, and `close`.
- UDP sockets through `socket`, `bind`, `connect`, `read`/`write`, `send`/`recv`,
  `sendto`/`recvfrom`, `poll`/`select`, and `close`.
- Raw ICMP sockets for BusyBox `ping` (delivering the exact IPv4 `total_len`
  packet without trailing Ethernet padding).

UDP `connect()` records the peer and allocates an ephemeral local port if needed. This
allows libc or BusyBox code that uses ordinary `write()` and `read()` on a connected
datagram socket to work, which is required by `nslookup`.

Both host NAT and guest UDP verify non-zero incoming UDP checksums (while
accepting IPv4 checksum `0` per RFC 768) and emit valid checksums on outgoing
datagrams.

## BusyBox Configuration

BusyBox networking applets are controlled by `user/busybox_lamp_min.config`.

Current practical notes:

- Common shell/file tools (`basename`, `cat`, `cp`, `cut`, `date`, `dd`, `dirname`,
  `du`, `env`, `find`, `head`, `ls`, `mkdir`, `mv`, `readlink`, `sort`, `tail`,
  `tr`, `wc`)
  plus process tools (`kill`, `ps`), procfs tools (`free`, `uptime`), and `ping`,
  `nc`, `nslookup`, and `wget` are
  enabled.
- `CONFIG_FEATURE_WGET_STATUSBAR` is disabled. The progress bar path depends on terminal/time behavior that is not yet robust enough in the guest libc/kernel combination, and it can stall after successful downloads.
- `wget -O - ...` is less reliable than saving to a file today. The recommended smoke test is plain `wget URL` followed by `cat`.

Rebuild/install BusyBox:

```bash
bash user/build_busybox.sh
bash user/install_busybox_to_disk.sh --input busybox-1.37.0/busybox --disk disk.img
```

## Verification

- Host unit tests (`ctest --test-dir build-release --output-on-failure`):
  - `ether_nat_test`: NAT ARP/ICMP/TCP/UDP/DNS/forwarding, odd-length checksums, unknown-flow `RST`, and closed-slot reclamation.
  - `guest_network_test`: guest IPv4/UDP/TCP state machine, zero-window recovery, `RST` error readiness, and `TIME_WAIT` recycling.
- VM selftests (`./build-release/lampvm test`): exercises `nat_rx_queue` and `pci_ethernet` across all four execution engines.
- End-to-end 4-core VM tests (`kernel/tests/network_vm_test.py`): supports `sockets`, `udp`, `wget`, `wget-name`, `shell-wget`, `nslookup`, `ping`, `nc-udp`, `nc-tcp-listen`, and `nc-udp-listen`.

## Debug Checklist

If `wget` regresses:

1. Verify the host server is reachable from the host.
2. Run with `LAMP_NET_TRACE=1` and check that SYN/SYN-ACK, request payload, response payload, and FIN move through NAT.
3. Use `wget http://10.0.2.2:8080/index.html` first; avoid `-O -` while debugging.
4. If the guest crashes during `read`, inspect socket read length handling first.
5. If the file is not created, inspect `open` flags, ext4 `O_CREAT`, and `unlink`.
