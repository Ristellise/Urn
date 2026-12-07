# Urn Python Tools

Standalone Python 3 diagnostic & developer utilities for Urn (zero third-party pip dependencies).

## Available Tools

### `pe_probe.py`
Inspects Windows PE32/PE64 executables, DLLs, or game directories for architecture, build timestamp, linker version, per-section Shannon entropy, and static packer/protector signatures (including exact **Enigma Protector** version detection via legacy `ENIGMA` markers and IEEE ICSG `TAGG` Taggant headers, plus UPX, ASPack, VMProtect, Themida/WinLicense, MPRESS, and SteamStub).

```bash
# Inspect a single binary (with section entropy)
python3 tools/pe_probe.py -s /path/to/Game.exe

# Scan an entire game folder recursively
python3 tools/pe_probe.py -r /path/to/game_dir

# JSON output
python3 tools/pe_probe.py --json /path/to/game_dir
```
