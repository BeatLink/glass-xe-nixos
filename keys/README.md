# ssh keys

Every `*.pub` file here becomes an authorized key for `root` on the Glass. Add your own public key and
`git add` it before building: a flake only sees tracked files.

```sh
cp ~/.ssh/id_ed25519.pub keys/me.pub
git add keys/me.pub
```

Without a key there is no way into the NixOS system (root has no password). The rescue image still gives a
root shell: `nix build .#rescue-bootimg`, then `fastboot boot` it and `telnet 172.16.42.1`.
