# 9.2.0-RME

Custom Buddy firmware based on [Prusa 9.2.0](https://github.com/prusa3d/Prusa-Firmware-Buddy/releases/tag/v9.2.0). This is an RME build, not an official Prusa binary.

## OctoPrint print checks

Pair with [OctoPrint RME Compatibility 0.1.0b169](https://github.com/Rylan-Meilutis/OctoPrint-RME-Compatibility/releases/tag/v0.1.0b169) or newer. Before a local text job streams, the printer evaluates the file's firmware, printer, feature and nozzle requirements using the native preview rules and the printer's configured check severity. Respond on the LCD or in OctoPrint. Fatal incompatibilities cannot be overridden. Tool mapping can add a check of the selected physical tools.

On machines with purge bucket tracking, the printer checks the current level and expected use before printing. **Empty** parks for emptying; only confirm Done after emptying the bucket. **Print** keeps mid-print monitoring on. **Ignore** suppresses it for that print only. You can also answer a mid-print bucket prompt from OctoPrint. Older plugins retain the legacy serial startup path.

## Firmware and models

- Adds CORE One L INDX support alongside CORE One INDX. Retains RME serial preparation, mapping, runout failover, Auto PA, pellet ejection settings, lighting and transfer safeguards.
- Includes upstream changes to INDX tool handling and cleaning, printer menus and dimming, and XL chamber control. The companion plugin shows bucket data and supported XL enclosure and heater fan controls when reported by the printer.
- Choose the BBF for your printer: `coreone`, `coreonel`, `coreone_indx`, `coreonel_indx`, `mk4`, `mk3.5`, `xl`, or `mini`. Do not interchange INDX and non-INDX firmware.
- MINI: `mini` is English only. Choose **one** `mini-en-xx` file for English plus Czech (cs), German (de), Spanish (es), French (fr), Italian (it), Japanese (ja), Polish (pl), or Ukrainian (uk).

## Installation and limits

Use a printer configured to accept custom firmware. Update only while idle. If upgrading from a build with unreliable serial staging, use the correct BBF on USB. The release manifest identifies both the downloadable file and its running application. Keep a copy of your previous working BBF.

See [upstream notes and known issues](https://github.com/prusa3d/Prusa-Firmware-Buddy/releases/tag/v9.2.0) before installation, including homing with a raised bed on CORE One L and chamber temperature waits on XL. Validation here covers builds, host tests and package checks, not physical printing or flashing on each model.
