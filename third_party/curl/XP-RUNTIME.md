# Windows XP libcurl runtime

`xp-runtime-8.20.0.zip` contains the exact libcurl DLL, license notices and
compatibility patches from the LunaCatalog 1.4 Windows XP release payload.

- libcurl 8.20.0 (Windows x86, XP target)
- OpenSSL 3.5.6 and zlib 1.3.1 linked statically
- Windows certificate store support through CryptoAPI
- Compatibility patch provenance: [cURL-build-win32](https://github.com/lordmulder/cURL-build-win32)

SHA-256 of `libcurl.dll`:
`a9fea38d9b46bbb029e418a2e9b181318ffdaff7252a486e1e6b890ad3e9f6e6`

The release packaging script extracts this dependency into the installer payload
and the portable ZIP. When replacing the runtime, retain its matching license
notices and patch provenance and update this file.
