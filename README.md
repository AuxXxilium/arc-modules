# Modules for Arc Redpill Loader

This repository hosts the module releases that Arc and Arx download: see [Releases](https://github.com/AuxXxilium/arc-modules/releases).
The sources and the build live in AuxXxilium/arc-modules-source (private). Each release carries one package per platform and kernel (`<platform>-<version>-<kernel>.tgz`), `firmware.tgz`, all of them in `modules-<version>.zip`, and the list of included modules (`modules-<version>.yml`).

Since 26.12.30 the modules carry security fixes taken over from the custom kernels and Linux 5.10. Three known holes are in the part of Synology's own kernel that is not a module (CVE-2026-43198, CVE-2026-72421, CVE-2026-98549): no module can close them, only the custom kernel, which has the fixes, or an update by Synology. CVE-2026-31414 (connection tracking helpers) stays open in both: its fix changes a structure that Synology's own netfilter modules share.

### Links

- <a href="https://github.com/AuxXxilium">Overview</a>
- <a href="https://xpenology.tech/wiki">FAQ & Wiki</a>
- <a href="https://github.com/AuxXxilium/arc/releases/latest">Download</a>

### Thanks
Code is based on the work of TTG, pocopico, jumkey, fbelavenuto, wjz304, PeterSuh-Q3 and others involved in continuing TTG's original redpill-load project.
