/*
    SPDX-License-Identifier: GPL-2.0-or-later
    NX2PC: system tray entries whose services do not exist on the console.
    Plasma runs every update script once per user (plasmashellrc [Updates]),
    for new and existing desktops. Each entry is a plugin with its own
    libraries inside plasmashell (no library sharing between processes on
    NX2PC), and several of them kept asking for services that can never
    start (sandbox 0.5.1, one Plasma start):
      battery          UPower (needs udev/systemd): failed system bus activation
      brightness       PowerDevil (not started on the console)
      cameraindicator  watches cameras through PipeWire (none): retried all the time
      devicenotifier   UDisks2 (needs udev/systemd): 16 failed activations
      mediacontroller  MPRIS players; (entry kept off)
      volume           PulseAudio/PipeWire (no sound server yet)
      manage-inputmethod  input method frameworks (none installed)
    They are not removed from Plasma: right click on the system tray >
    Configure System Tray > Entries shows them again ("Shown when relevant").
    Kept: notifications, clipboard, keyboard layout, accessibility tools.
*/
const nx2Disabled = [
    "org.kde.plasma.battery",
    "org.kde.plasma.brightness",
    "org.kde.plasma.cameraindicator",
    "org.kde.plasma.devicenotifier",
    "org.kde.plasma.mediacontroller",
    "org.kde.plasma.volume",
    "org.kde.plasma.manage-inputmethod",
];

function nx2List(value) {
    if (!value) {
        return [];
    }
    if (typeof value === "string") {
        return value.split(",").filter(function (s) { return s.length > 0; });
    }
    return Array.prototype.slice.call(value);
}

// tray: the system tray applet itself (Plasma 6.8 keeps its entries as
// nested applets and their list in its own [General] group) or, in older
// layouts, its separate containment (SystrayContainmentId)
function nx2TrimTray(tray) {
    tray.currentConfigGroup = ["General"];
    const extra = nx2List(tray.readConfig("extraItems")).filter(function (p) {
        return nx2Disabled.indexOf(p) < 0;
    });
    // known items are not enabled again by the tray's plugin registry
    const known = nx2List(tray.readConfig("knownItems"));
    for (const p of nx2Disabled) {
        if (known.indexOf(p) < 0) {
            known.push(p);
        }
    }
    print("NX2PC: system tray entries now " + extra.join(","));
    tray.writeConfig("extraItems", extra);
    tray.writeConfig("knownItems", known);
    // the tray stops the entries that are no longer in extraItems
    tray.reloadConfig();
    if (typeof tray.widgets === "function") {
        const widgets = tray.widgets();
        for (const i in widgets) {
            if (nx2Disabled.indexOf(widgets[i].type) >= 0) {
                widgets[i].remove();
            }
        }
    }
}

const nx2Containments = desktops().concat(panels());
for (const c in nx2Containments) {
    const widgets = nx2Containments[c].widgets();
    for (const i in widgets) {
        if (widgets[i].type !== "org.kde.plasma.systemtray") {
            continue;
        }
        widgets[i].currentConfigGroup = [];
        const trayId = widgets[i].readConfig("SystrayContainmentId");
        const tray = trayId ? desktopById(trayId) : null;
        nx2TrimTray(tray ? tray : widgets[i]);
    }
}
