# Modifications

This copy of netbird-lite 0.3.0 (commit db04fbf of
https://github.com/insight-it-gmbh/netbird-esp32) was modified for RemoteBird:

- ESP-IDF 6 hash API and GCC 16 build fixes.
- `nbl_netmap.c`: decodes the peer FQDN of `RemotePeerConfig`.
- `nbl_ctrl.c`, `include/netbird_lite.h`: peer names and `nbl_get_peers()` for a peer list.
- `nbl_ctrl.c`, `nbl_wg.c`, `nbl_wg.h`: inbound traffic is blocked when an ACL update cannot be applied
  (`nbl_acl_block_inbound()`), instead of keeping a stale ACL.
- `nbl_relay.c`: outgoing WebSocket frames are built in place to save RAM.
