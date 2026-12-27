# rom/

Put your own cartridge image here. Nothing in this directory except this README
is ever committed.

| File | What | Size | SHA-256 |
|---|---|---|---|
| your image, e.g. `advance-wars-2-usa.gba` | *Advance Wars 2: Black Hole Rising* (USA) | 8,388,608 bytes, headerless | `ef3cc89273f9df88020f07751ea6306b25c39df01893822fe431550eedf9b134` |

The digests are of the bare image. If your copy has a 512-byte copier header,
remove it first. The build gate is the SHA-256 above and the size. The file name
must end in `.gba`.

Then:

    platform/native/build-aw2.sh rom/advance-wars-2-usa.gba
