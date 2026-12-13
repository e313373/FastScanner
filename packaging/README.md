# Package manager manifests

Ready-to-submit manifests for the latest release. Scoop and Chocolatey are at 1.1.0; winget has 1.0.0 (submitted) and 1.1.0 (to submit once 1.0.0 is merged). All three download the release zip
`FastScanner-v<version>-win-x64.zip` (1.1.0: SHA-256 `b482892a04a8b260da55340df40557521b457035f76238369dc38163fd5f54b2`)
and put `fsscan` and `FastScanner` on the PATH. They work only once the repository and the release are
public: the package managers download the zip from GitHub.

| Manager | Files | Checked locally | Submit to |
|---|---|---|---|
| winget | `winget/1.0.0/*.yaml` | `winget validate --manifest winget\1.0.0` passes | pull request to https://github.com/microsoft/winget-pkgs under `manifests/e/e313373/FastScanner/1.0.0/` |
| Scoop | `scoop/fastscanner.json` | JSON parses; paths match the zip | not in a public bucket yet: `Extras` takes projects with at least 100 GitHub stars or 50 forks. Until then it installs straight from this repository (below) |
| Chocolatey | `chocolatey/` | `choco pack` builds the package | `choco push fastscanner.1.0.0.nupkg --source https://push.chocolatey.org/` with an API key from a community.chocolatey.org account; it then goes through automated checks and human moderation |

## Install with Scoop now

```
scoop install https://raw.githubusercontent.com/e313373/FastScanner/main/packaging/scoop/fastscanner.json
```

## For a new release
1. Push a tag `v<version>`: GitHub Actions (`.github/workflows/build.yml`) builds the exes, zips them as
   `FastScanner-v<version>-win-x64.zip` and creates a draft release with the files and `SHA256SUMS.txt`.
   Publish the draft.
2. Take the zip hash from `SHA256SUMS.txt` in the release.
3. Update the version, URL and hash in all three places. Scoop's `checkver` / `autoupdate` can
   do it for the Scoop manifest; `wingetcreate update e313373.FastScanner --version <version> --urls <url>`
   does it for winget.
4. Validate (`winget validate`, `choco pack`) and submit as above.
