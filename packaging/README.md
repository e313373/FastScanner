# Package manager manifests

Ready-to-submit manifests for release v1.0.0. All three download the release zip
`FastScanner-v1.0.0-win-x64.zip` (SHA-256 `8d75857b6f5cda85b7a78caa393d54ee5de2eef012c03285c4e89ea473e8f745`)
and put `fsscan` and `FastScanner` on the PATH. They work only once the repository and the release are
public: the package managers download the zip from GitHub.

| Manager | Files | Checked locally | Submit to |
|---|---|---|---|
| winget | `winget/1.0.0/*.yaml` | `winget validate --manifest winget\1.0.0` passes | pull request to https://github.com/microsoft/winget-pkgs under `manifests/e/e313373/FastScanner/1.0.0/` |
| Scoop | `scoop/fastscanner.json` | JSON parses; paths match the zip | pull request to the `Extras` bucket (https://github.com/ScoopInstaller/Extras, `bucket/fastscanner.json`), or a bucket of our own |
| Chocolatey | `chocolatey/` | `choco pack` builds the package | `choco push fastscanner.1.0.0.nupkg --source https://push.chocolatey.org/` with an API key from a community.chocolatey.org account; it then goes through automated checks and human moderation |

## For a new release
1. Build, zip as `FastScanner-v<version>-win-x64.zip` with the files under a top-level `FastScanner\` folder.
2. Get the hash: `(Get-FileHash <zip> -Algorithm SHA256).Hash`.
3. Update the version, URL and hash in all three places. Scoop's `checkver` / `autoupdate` can
   do it for the Scoop manifest; `wingetcreate update e313373.FastScanner --version <version> --urls <url>`
   does it for winget.
4. Validate (`winget validate`, `choco pack`) and submit as above.
