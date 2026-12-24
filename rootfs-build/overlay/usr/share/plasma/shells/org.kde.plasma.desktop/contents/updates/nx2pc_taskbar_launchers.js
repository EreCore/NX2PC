/*
    SPDX-License-Identifier: GPL-2.0-or-later
    NX2PC: Plasma's task manager pins System Settings, Discover, the file
    manager and the web browser by default. Discover is not installed on
    NX2PC, so its pinned launcher showed as an empty white page in the
    panel of every new desktop. This update script runs once per user (new
    and existing desktops) and removes launchers of applications that are
    not installed; the user can pin them again at any time.
*/
const nx2Default = "applications:systemsettings.desktop,applications:org.kde.discover.desktop,preferred://filemanager,preferred://browser";

function nx2List(value) {
    if (!value) {
        return [];
    }
    if (typeof value === "string") {
        return value.split(",").filter(function (s) { return s.length > 0; });
    }
    return Array.prototype.slice.call(value);
}

function nx2Installed(launcher) {
    if (launcher.indexOf("applications:") !== 0) {
        return true;    // preferred://..., file:// and similar stay
    }
    const id = launcher.substring("applications:".length);
    return applicationExists(id);
}

const nx2Panels = panels();
for (const p in nx2Panels) {
    const widgets = nx2Panels[p].widgets();
    for (const i in widgets) {
        const w = widgets[i];
        if (w.type !== "org.kde.plasma.icontasks" && w.type !== "org.kde.plasma.taskmanager") {
            continue;
        }
        w.currentConfigGroup = ["General"];
        let launchers = nx2List(w.readConfig("launchers"));
        if (launchers.length === 0) {
            launchers = nx2List(nx2Default);
        }
        const kept = launchers.filter(nx2Installed);
        print("NX2PC: task manager launchers now " + kept.join(","));
        w.writeConfig("launchers", kept);
        w.reloadConfig();
    }
}
