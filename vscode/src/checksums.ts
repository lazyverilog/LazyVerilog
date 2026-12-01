// SHA-256 checksums keyed by version then platform.
// Updated by CI alongside lua/lazyverilog/checksums.lua.
export const RELEASE_CHECKSUMS: Record<string, Record<string, string>> = {
  "v2.3.1": {
    "linux-x64": "ed1b45f173793cdc0d351bff4190bc63032ce65c5e033bf29dc1caeb90b6d4e4",
    "linux-arm64": "f6f0dd07acc8b51ce17ca35652c86bf4714ce8325316a8fb20c3bcd68e9a8a70",
    "linux-x64-static": "fe2db6eba26c2c684c4db4db97a0a68373166d8290bc7736d4a4f6bb1cbad1f1",
    "linux-arm64-static": "c01cbed0297aaab9a9b36ef96779a81f532d2d23e3de50331dbaa47521372f80",
    "darwin-x64": "679f4a2de371700ca54abd9b695270cf51cd36163522b06111444ec95292f28e",
    "darwin-arm64": "6d3b0e19a85fdea7f956fe80786bee168505c253f634a10785948e9417403aff",
    "windows-x64": "dd33efea504b282a61464dbd205a4b493dcf7ba21ff1ef6687976d997fbe1b80",
  },
};
