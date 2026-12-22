# Optional compiled-script profiles

The default extension and older private archives leave `CafecitoExtensions::bytecode_profile` unset. They retain the existing GDBC serializer and loader. A private archive may install an immutable, process-lifetime profile at static initialization. Relink the editor and each template from kits containing this interface. Compare their `--bytecode-profile` and `--key-fingerprint` outputs before distribution. The bytecode ABI checks still apply independently.

A profile replaces the four magic bytes with a 16-byte identifier. It must not begin with GDBC. The serializer encodes sanitized VM words, transforms the assembled payload, then applies optional compression. The loader validates the profile before reading the header, decodes the bounded payload after decompression, and restores words before fixups and verification. This affects dependency discovery, skeleton loads and full loads. The VM sees its normal instruction format.

A profiled editor requires compiled GDScript export. Release presets must encrypt the PCK with include filter `*` and no exclusions. An absent export key uses the embedded key. A conflicting key or `CAFECITO_EXPECTED_BYTECODE_ID` fails the export. Use external .gd scripts. Release templates can be built with `--extra-flag gdscript_frontend=no`. Keep the editor front end enabled.

## Content packs

The editor, debug templates, LibGodot SDK and test builds include the protected pack writer. Release game templates omit the writer and its script binding. They can still mount protected packs and create ordinary packs with `PCKPacker.pck_start`. Build new release kits to pick up this change. Release errors keep their return values while omitting crypto conditions and explanations. Use a debug template for detailed diagnostics.

`PCKPacker.pck_start_protected(path, alignment)` requires a private provider and nonzero embedded key. It encrypts the directory and all file entries, including buffer entries. It uses the existing PCK v4 encrypted representation. The IV is derived from the path or directory context and complete buffered plaintext using HMAC-SHA256. Identical inputs, ordering and alignment reproduce the same bytes. This reveals repeated content. The format retains Godot's plaintext checksums and gives no guarantee of publisher authenticity. Validate trusted distribution metadata before mounting.

Keep script profiles independent from content. Native resources, shaders, protobuf data, paths, animation names and contracts shared with content must remain stable. A different script profile can reuse a content pack if the content key, pack magic, engine and data schema remain compatible. This guarantee excludes executable scripts.

Run the engine doctests and the private repository's protected round-trip gate before releasing a new kit. The latter uses disposable secrets and exercises a pair of differently profiled clients.
