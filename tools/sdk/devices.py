"""`recomp devices`: the iPhones, iPads and iOS simulators an iOS build can be run on (`recomp run --platform ios
--device ID`), traced on (`recomp trace --device ID`) and, with a cable, shown in the studio's viewport.

On macOS, devices come from Xcode's devicectl and simulators from simctl. --json gives each with its ID, name,
model, OS version, kind (device or simulator), the platform its builds are for and whether it can be used now.
"""
import json
import subprocess
import tempfile
from pathlib import Path

from . import host, theme

# devicectl's transportType: how the Mac reaches a device
TRANSPORTS = {"wired": "USB", "localNetwork": "network"}


def physical_devices():
    """The iPhones and iPads paired with this Mac, from `devicectl list devices`."""
    with tempfile.TemporaryDirectory() as folder:
        output = Path(folder) / "devices.json"
        listed = subprocess.run(["xcrun", "devicectl", "list", "devices", "--json-output", str(output)],
                                capture_output=True, text=True)
        if listed.returncode != 0 or not output.is_file():
            return []
        result = json.loads(output.read_text()).get("result", {})
    devices = []
    for device in result.get("devices", []):
        hardware = device.get("hardwareProperties", {})
        properties = device.get("deviceProperties", {})
        connection = device.get("connectionProperties", {})
        if hardware.get("reality") != "physical" or hardware.get("platform") != "iOS":
            continue
        transport = TRANSPORTS.get(connection.get("transportType", ""), "")
        connected = connection.get("tunnelState") == "connected" or transport == "USB"
        devices.append({
            "id": hardware.get("udid", device.get("identifier", "")),
            "name": properties.get("name", "iOS device"),
            "model": hardware.get("marketingName", hardware.get("productType", "")),
            "os": properties.get("osVersionNumber", ""),
            "kind": "device",
            "platform": "ios",
            "connection": transport,
            "available": connected,
            # the viewport shows a device's screen through the Mac's capture of devices on a cable
            "can_show_screen": transport == "USB",
            "state": ("connected by " + transport) if connected else "not connected",
        })
    return devices


def simulators():
    """The iOS simulators Xcode has, from `simctl list devices`."""
    listed = subprocess.run(["xcrun", "simctl", "list", "devices", "-j"], capture_output=True, text=True)
    if listed.returncode != 0:
        return []
    found = []
    for runtime, devices in json.loads(listed.stdout).get("devices", {}).items():
        if ".iOS-" not in runtime:
            continue
        os_version = runtime.rsplit(".iOS-", 1)[1].replace("-", ".")
        for device in devices:
            available = device.get("isAvailable", False)
            state = device.get("state", "").lower()
            found.append({
                "id": device["udid"],
                "name": device.get("name", "Simulator"),
                "model": device.get("name", ""),
                "os": os_version,
                "kind": "simulator",
                "platform": "ios-simulator",
                "connection": "",
                "available": available,
                "can_show_screen": False,   # a simulator has its own window
                "state": state if available else "unavailable: " + device.get("availabilityError", "no runtime"),
            })
    return found


def list_devices():
    if not host.MACOS:
        raise host.Unsupported("iOS devices can only be used from a Mac")
    return physical_devices() + simulators()


def find(device_id):
    """The listed device with this ID."""
    for device in list_devices():
        if device["id"] == device_id:
            return device
    raise host.Unsupported("no device or simulator %s: `recomp devices` lists them" % device_id)


def run(arguments):
    try:
        devices = list_devices()
    except host.Unsupported as problem:
        if arguments.json:
            print("[]")
            return 0
        theme.error(str(problem))
        return 1
    if arguments.json:
        print(json.dumps(devices, indent=2))
        return 0
    theme.banner("Devices")
    if not devices:
        theme.note("none: pair an iPhone or iPad in Xcode's Devices window, or add a simulator there")
    for device in devices:
        print("  " + theme.paint(device["name"], theme.TEXT, bold=True) + "  " + theme.tag(device["kind"]) +
              "  " + device["model"] + (" (iOS %s)" % device["os"] if device["os"] else ""))
        theme.note("  %s  %s" % (device["id"], device["state"]))
    return 0


def add_command(commands):
    devices = commands.add_parser("devices", help="the iPhones, iPads and iOS simulators builds can run on")
    devices.add_argument("--json", action="store_true", help="as JSON")
    devices.set_defaults(handler=run)
