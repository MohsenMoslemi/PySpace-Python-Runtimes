# First publish checklist

1. Push this repository seed to the `main` branch.
2. Open **Actions** and enable workflows if GitHub asks.
3. Run **Build and publish Android CPython runtime** with `3.13.18` and API `30`.
4. Wait for the build job to finish. A successful run creates Release `python-3.13.18`, uploads the two archives plus `release-manifest.json` and `SHA256SUMS`, then commits the matching entry to `catalog.json`.
5. Confirm that `catalog.json` contains `android-cpython-3.13.18` and that the Release has all four assets.

The app must not be pointed at a catalog entry until step 5 succeeds. The existing prebuilt 3.13.18 archives have been independently hash-checked and can be used as a fallback if the first hosted build fails, but the workflow is the reproducible source of future releases.
