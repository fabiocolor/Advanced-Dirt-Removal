# Maintainer Release Notes

This page is for repository maintainers only.

End-user docs:
- `docs/INSTALL.md`

Maintainer/build/release references:
- `installers/win/AdvancedDirtRemoval.iss`
- `installers/win/build_installer.ps1`
- `installers/mac/build_pkg.sh`

Policy:
- Public release assets: ZIP installers + `.setting` files + `INSTALL.md`
- Internal security and check files stay with the maintainer, not in public release downloads.
- No GitHub Actions or any CI workflows. Never add `.github/workflows`. Releases for every platform are built locally by Fabio.

Winget/automation note (Windows installer):
- Use explicit Inno silent switches in manifests:
- `Silent: /VERYSILENT /SUPPRESSMSGBOXES /NOCANCEL /NORESTART /SP-`
- `SilentWithProgress: /SILENT /SUPPRESSMSGBOXES /NOCANCEL /NORESTART /SP-`
