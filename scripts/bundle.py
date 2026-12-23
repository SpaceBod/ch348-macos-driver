import argparse
import plistlib
import shutil
import subprocess
from datetime import datetime
from pathlib import Path

VENDOR_WCH = 0x1A86
CHIPS = {
    "CH348": {"product": 0x55D9, "ports": 8, "device": "MuxDevice", "port": "MuxPort"},
    "CH9344": {"product": 0xE018, "ports": 4, "device": "MuxDevice", "port": "MuxPort"},
    "CH344": {"product": 0x55D5, "ports": 4, "device": "CdcDevice", "port": "CdcPort"},
}


def port_properties(dext_id, port_class, index):
    return {
        "CFBundleIdentifierKernel": "com.apple.driver.driverkit.serial",
        "IOClass": "IOUserSerial",
        "IOUserClass": port_class,
        "IOUserServerName": dext_id,
        "PortIndex": index,
        "HiddenPort": False,
    }


def personality(dext_id, chip):
    entry = {
        "CFBundleIdentifier": dext_id,
        "CFBundleIdentifierKernel": "com.apple.kpi.iokit",
        "IOClass": "IOUserService",
        "IOUserClass": chip["device"],
        "IOUserServerName": dext_id,
        "IOProviderClass": "IOUSBHostDevice",
        "IOProbeScore": 100000,
        "idVendor": VENDOR_WCH,
        "idProduct": chip["product"],
    }
    for index in range(chip["ports"]):
        entry[f"Port{index}"] = port_properties(dext_id, chip["port"], index)
    return entry


def newest_profile(folder, bundle_id):
    candidates = []
    for path in Path(folder).glob("*.provisionprofile"):
        decoded = subprocess.run(
            ["security", "cms", "-D", "-i", str(path)], capture_output=True, check=True
        ).stdout
        profile = plistlib.loads(decoded)
        entitlements = profile["Entitlements"]
        identifier = entitlements.get("com.apple.application-identifier", "")
        if identifier.partition(".")[2] == bundle_id and profile["ExpirationDate"] > datetime.now():
            candidates.append((profile["ExpirationDate"], profile["CreationDate"], path, identifier))
    if not candidates:
        raise SystemExit(f"No valid provisioning profile for {bundle_id} in {folder}")
    return max(candidates)[2:]


def install_signing(profiles, bundle_id, bundle, template, output, identifier_keys):
    profile, identifier = newest_profile(profiles, bundle_id)
    shutil.copy(profile, bundle / "embedded.provisionprofile")
    entitlements = plistlib.loads(Path(template).read_bytes())
    entitlements |= {key: identifier for key in identifier_keys}
    entitlements["com.apple.developer.team-identifier"] = identifier.partition(".")[0]
    write_plist(Path(output), entitlements)


def write_plist(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(plistlib.dumps(content))


def main():
    parser = argparse.ArgumentParser()
    for name in ("app", "dext", "dext-id", "host-id", "version", "build", "profiles", "min-macos", "min-driverkit",
                 "driver-entitlements", "host-entitlements"):
        parser.add_argument(f"--{name}", required=True)
    args = parser.parse_args()
    app, dext = Path(args.app), Path(args.dext)
    common = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleShortVersionString": args.version,
        "CFBundleVersion": args.build,
    }
    write_plist(app / "Contents/Info.plist", common | {
        "CFBundleExecutable": "CH34X",
        "CFBundleIdentifier": args.host_id,
        "CFBundleName": "CH34X",
        "CFBundlePackageType": "APPL",
        "CFBundleSupportedPlatforms": ["MacOSX"],
        "LSMinimumSystemVersion": args.min_macos,
        "LSUIElement": True,
        "DriverIdentifier": args.dext_id,
    })
    write_plist(dext / "Info.plist", common | {
        "CFBundleExecutable": args.dext_id,
        "CFBundleIdentifier": args.dext_id,
        "CFBundleName": args.dext_id,
        "CFBundleDisplayName": "CH34X Serial Driver",
        "CFBundlePackageType": "DEXT",
        "CFBundleSupportedPlatforms": ["DriverKit"],
        "OSBundleUsageDescription": "Serial ports for WCH CH348, CH344 and CH9344 USB adapters",
        "OSMinimumDriverKitVersion": args.min_driverkit,
        "OSBundleLibraries": {
            "com.apple.kpi.iokit": "19.0",
            "com.apple.driver.driverkit.serial": "19.0",
        },
        "IOKitPersonalities": {name: personality(args.dext_id, chip) for name, chip in CHIPS.items()},
    })
    (app / "Contents/MacOS").mkdir(parents=True, exist_ok=True)
    install_signing(args.profiles, args.host_id, app / "Contents", "host/host.entitlements", args.host_entitlements,
                    ["com.apple.application-identifier"])
    install_signing(args.profiles, args.dext_id, dext, "driver/driver.entitlements", args.driver_entitlements,
                    ["application-identifier", "com.apple.application-identifier"])


if __name__ == "__main__":
    main()
