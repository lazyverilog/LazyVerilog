// SHA-256 checksums keyed by version then platform.
// Updated by CI alongside lua/lazyverilog/checksums.lua.
export const RELEASE_CHECKSUMS: Record<string, Record<string, string>> = {
  "v2.3.0": {
    "linux-x64": "627c8fdfef0880224a71a7a4717e8a37dcb3676e093738ef13427e8dea50313f",
    "linux-arm64": "776480c25c9f9645bd1ab07219539f625272e891432120e186fdb3eb2e2cfd87",
    "linux-x64-static": "fe2db6eba26c2c684c4db4db97a0a68373166d8290bc7736d4a4f6bb1cbad1f1",
    "linux-arm64-static": "c01cbed0297aaab9a9b36ef96779a81f532d2d23e3de50331dbaa47521372f80",
    "darwin-x64": "e31d0cef225cb746a9164829fb020f3a6cbf102051b2c7888aa38d2753006340",
    "darwin-arm64": "1f6c8ad9c6325a9bd9777ed1d78f5a1589a289b3f4d6746444d4df88287350cf",
    "windows-x64": "c7e757fc40cc76547c2b39737ca90597d6e39cfbbdcdda4891ff6a7d18fef188",
  },
};
