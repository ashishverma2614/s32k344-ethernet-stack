# Changelog

All notable changes to this project are recorded here. Versions follow
[semantic versioning](https://semver.org/).

## 1.0.0

First public release.

### Added

- Ethernet MAC driver for the Synopsys DWC_EQOS in the S32K344, with
  descriptor rings, DMA and interrupt-driven receive.
- KSZ8091 PHY driver over RMII and MDIO, with link supervision.
- ARP with announcement, IPv4 with a default route, ICMP echo.
- UDP with per-port broadcast opt-in.
- DHCP client: discover, request, renew, rebind, and fallback to a static
  address.
- TCP to RFC 9293 with RFC 6298 timing, RFC 5681 congestion control, Nagle,
  zero-window probes, RFC 5961 challenge ACKs and RFC 1337 TIME-WAIT
  protection.
- HTTP status page, and DNS, HTTP and SNTP clients.
- 43 self tests that run on every boot, the same protocol tests built for a
  PC, and test scripts for Windows and Linux peers.
- Own start-up code, boot header, linker script and register map: the
  firmware needs no vendor source file.
- Documentation: README, test plan with results, TCP design, a beginner's
  course in networking built around the board, and a generated API
  reference.

### Known issues

- See section 16 of the README: an unexplained hang seen once on a busy home
  network, connection slots exhausted by a reloading browser, and a status
  page label that overstates frame loss.

Copyright (c) 2026 Ashish kumar Verma. MIT license.
