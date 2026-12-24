# Network templates

Reference files only. None is active after installation, and the Aether image does not ship the programs
they configure (`wpa_supplicant`, `nft`, `dropbear`).

- `wpa-wpa2.example.conf`, `wpa3-sae.example.conf`, `wpa-enterprise.example.conf`: copy to
  `/etc/aether/wifi/NAME.conf`, mode 0600, root-owned; `aether network wifi connect IFACE NAME`.
- `firewall.nft`: copy to `/etc/aether/firewall.nft`; `aether network firewall apply`.
- `ssh.service.example`: copy to `/etc/aether/ass/services/ssh.service`, add public keys, then
  `aether service start ssh`. Password and root logins are disabled.
