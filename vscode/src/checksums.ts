// SHA-256 checksums keyed by version then platform.
// Updated by CI alongside lua/lazyverilog/checksums.lua.
export const RELEASE_CHECKSUMS: Record<string, Record<string, string>> = {
  "v2.3.2": {
    "linux-x64": "0f40fa022722b7b92f15e4d12bc701e59501fdb01a03c8ecf0c7b9281c23b4df",
    "linux-arm64": "f8337c81c997001bcb70c2f318725f1252dcab5e58ccac2e82e34fef613c23d1",
    "linux-x64-static": "d5822b82b11b4f9ebb28e0548b048c5ab4371e7926afc311966b57511012ab3f",
    "linux-arm64-static": "9c1d1c9984da864a21fa45224a727a6583a9f594c48a6aba1ba93b1487bc2013",
    "darwin-x64": "d02e8d4429c61078c24c34baa3cc22eee25cb0a9bbd5f56ad5c2688b77dcc983",
    "darwin-arm64": "da91ccb5d5719b905b48af53678a02448acb2d64c4e27273d66a41f8340e965c",
    "windows-x64": "9443799adf06ce8b6eb6961f5d3109ce8291c932704e60862ad532255da28d51",
  },
};
