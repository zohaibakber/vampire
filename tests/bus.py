#!/usr/bin/env python3
"""Fake NetworkManager and BlueZ D-Bus services on a private system bus."""

import os
import sys
import dbus
import dbus.service
import dbus.mainloop.glib
from gi.repository import GLib

NM_SERVICE = "org.freedesktop.NetworkManager"
NM_OM_PATH = "/org/freedesktop"
NM_PATH = "/org/freedesktop/NetworkManager"
NM_IFACE = "org.freedesktop.NetworkManager"
NM_DEV_IFACE = "org.freedesktop.NetworkManager.Device"
NM_WIFI_IFACE = "org.freedesktop.NetworkManager.Device.Wireless"
NM_AP_IFACE = "org.freedesktop.NetworkManager.AccessPoint"
NM_AC_IFACE = "org.freedesktop.NetworkManager.Connection.Active"
NM_CONN_IFACE = "org.freedesktop.NetworkManager.Settings.Connection"

BT_SERVICE = "org.bluez"
BT_MGR_PATH = "/org/bluez"
BT_ADAPTER_PATH = "/org/bluez/hci0"
BT_AGENT_MGR_IFACE = "org.bluez.AgentManager1"
BT_ADAPTER_IFACE = "org.bluez.Adapter1"
BT_DEVICE_IFACE = "org.bluez.Device1"
BT_BATTERY_IFACE = "org.bluez.Battery1"

OM_IFACE = "org.freedesktop.DBus.ObjectManager"
PROPS_IFACE = "org.freedesktop.DBus.Properties"

RIGHT_PSK = "correcthorse"


def ssid_bytes(s: str):
    return dbus.Array([dbus.Byte(b) for b in s.encode("utf-8")], signature="y")


class FakeConnection(dbus.service.Object):
    def __init__(self, nm, path, settings):
        super().__init__(nm.bus, path)
        self.nm = nm
        self.path = path
        self.settings = settings

    @dbus.service.method(NM_CONN_IFACE, in_signature="", out_signature="a{sa{sv}}")
    def GetSettings(self):
        # Never expose secrets in GetSettings, matching real NetworkManager.
        out = {}
        for sec, props in self.settings.items():
            clean = {}
            for k, v in props.items():
                if k in ("psk", "wep-key0"):
                    continue
                clean[k] = v
            out[sec] = dbus.Dictionary(clean, signature="sv")
        return dbus.Dictionary(out, signature="sa{sv}")

    @dbus.service.method(NM_CONN_IFACE, in_signature="", out_signature="")
    def Delete(self):
        self.nm.deleted_conns.append(self.path)
        self.nm.remove_connection(self.path)


class FakeActiveConnection(dbus.service.Object):
    def __init__(self, nm, path):
        super().__init__(nm.bus, path)
        self.nm = nm
        self.path = path

    @dbus.service.signal(NM_AC_IFACE, signature="uu")
    def StateChanged(self, state, reason):
        pass


class FakeWifiDevice(dbus.service.Object):
    def __init__(self, nm, path):
        super().__init__(nm.bus, path)
        self.nm = nm
        self.path = path

    @dbus.service.signal(NM_DEV_IFACE, signature="uuu")
    def StateChanged(self, new_state, old_state, reason):
        pass

    @dbus.service.method(NM_WIFI_IFACE, in_signature="a{sv}", out_signature="")
    def RequestScan(self, options):
        self.nm.scans += 1


class FakeNM(dbus.service.Object):
    def __init__(self, bus):
        self.bus = bus
        self.bus_name = dbus.service.BusName(NM_SERVICE, bus)
        super().__init__(bus, NM_OM_PATH)
        self.wireless_enabled = True
        self.wireless_hw_enabled = True
        self.dev_path = "/org/freedesktop/NetworkManager/Devices/1"
        self.dev_state = 30
        self.active_ap = "/"
        self.active_conn = "/"
        self.next_conn = 2
        self.next_ac = 1
        self.scans = 0
        self.deleted_conns = []
        self.conns = {}
        self.conn_objs = {}
        self.active_conns = {}
        self.ac_objs = {}
        self.aps = {
            "/org/freedesktop/NetworkManager/AccessPoint/1": {
                "Ssid": ssid_bytes("SavedHome"),
                "Strength": dbus.Byte(70),
                "Flags": dbus.UInt32(1),
                "WpaFlags": dbus.UInt32(0x100),
                "RsnFlags": dbus.UInt32(0x100),
            },
            "/org/freedesktop/NetworkManager/AccessPoint/2": {
                "Ssid": ssid_bytes("SavedHome"),
                "Strength": dbus.Byte(88),
                "Flags": dbus.UInt32(1),
                "WpaFlags": dbus.UInt32(0x100),
                "RsnFlags": dbus.UInt32(0x100),
            },
            "/org/freedesktop/NetworkManager/AccessPoint/3": {
                "Ssid": ssid_bytes("NewLab"),
                "Strength": dbus.Byte(64),
                "Flags": dbus.UInt32(1),
                "WpaFlags": dbus.UInt32(0x100),
                "RsnFlags": dbus.UInt32(0x100),
            },
        }
        self.dev_obj = FakeWifiDevice(self, self.dev_path)
        self.mgr_obj = FakeNMMgr(self)
        self.add_connection(
            "/org/freedesktop/NetworkManager/Settings/1",
            {
                "connection": {"id": "SavedHome", "type": "802-11-wireless"},
                "802-11-wireless": {"ssid": ssid_bytes("SavedHome")},
                "802-11-wireless-security": {"key-mgmt": "wpa-psk", "psk": RIGHT_PSK},
            },
        )

    def add_connection(self, path, settings):
        self.conns[path] = settings
        self.conn_objs[path] = FakeConnection(self, path, settings)
        self.InterfacesAdded(path, {NM_CONN_IFACE: {}})

    def remove_connection(self, path):
        if path in self.conns:
            del self.conns[path]
        obj = self.conn_objs.pop(path, None)
        if obj:
            obj.remove_from_connection()
        self.InterfacesRemoved(path, [NM_CONN_IFACE])

    @dbus.service.signal(OM_IFACE, signature="oa{sa{sv}}")
    def InterfacesAdded(self, path, ifaces):
        pass

    @dbus.service.signal(OM_IFACE, signature="oas")
    def InterfacesRemoved(self, path, ifaces):
        pass

    @dbus.service.method(OM_IFACE, in_signature="", out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        objs = {
            NM_PATH: {
                NM_IFACE: {
                    "WirelessEnabled": dbus.Boolean(self.wireless_enabled),
                    "WirelessHardwareEnabled": dbus.Boolean(self.wireless_hw_enabled),
                }
            },
            self.dev_path: {
                NM_DEV_IFACE: {
                    "DeviceType": dbus.UInt32(2),
                    "State": dbus.UInt32(self.dev_state),
                    "Interface": dbus.String("wlfake0"),
                    "ActiveConnection": dbus.ObjectPath(self.active_conn),
                },
                NM_WIFI_IFACE: {
                    "ActiveAccessPoint": dbus.ObjectPath(self.active_ap),
                    "AccessPoints": dbus.Array(
                        [dbus.ObjectPath(p) for p in self.aps], signature="o"
                    ),
                },
            },
        }
        for p, props in self.aps.items():
            objs[p] = {NM_AP_IFACE: props}
        for p in self.conns:
            objs[p] = {NM_CONN_IFACE: {}}
        for p, ac in self.active_conns.items():
            objs[p] = {NM_AC_IFACE: ac}
        return dbus.Dictionary(objs, signature="oa{sa{sv}}")

    def activate(self, conn_path, ap_path, ok):
        ac_path = f"/org/freedesktop/NetworkManager/ActiveConnection/{self.next_ac}"
        self.next_ac += 1
        ac_obj = FakeActiveConnection(self, ac_path)
        self.ac_objs[ac_path] = ac_obj
        ssid = bytes(self.conns[conn_path]["802-11-wireless"]["ssid"]).decode("utf-8", "replace")
        self.active_conns[ac_path] = {
            "Connection": dbus.ObjectPath(conn_path),
            "SpecificObject": dbus.ObjectPath(ap_path),
            "Id": dbus.String(ssid),
            "Type": dbus.String("802-11-wireless"),
            "State": dbus.UInt32(1),
        }

        def finish():
            if ok:
                self.active_conns[ac_path]["State"] = dbus.UInt32(2)
                self.active_ap = ap_path
                self.active_conn = ac_path
                old = self.dev_state
                self.dev_state = 100
                self.dev_obj.StateChanged(100, old, 0)
                ac_obj.StateChanged(2, 1)
            else:
                self.active_conns[ac_path]["State"] = dbus.UInt32(4)
                old = self.dev_state
                self.dev_state = 120
                self.dev_obj.StateChanged(120, old, 7)  # NO_SECRETS
                ac_obj.StateChanged(4, 9)  # NO_SECRETS
                self.active_conns.pop(ac_path, None)
                ac_obj.remove_from_connection()
                self.ac_objs.pop(ac_path, None)
            return False

        GLib.timeout_add(40, finish)
        return ac_path

    def deactivate(self, ac_path):
        ac = self.active_conns.pop(ac_path, None)
        ac_obj = self.ac_objs.pop(ac_path, None)
        if ac_obj:
            ac_obj.StateChanged(4, 2)
            ac_obj.remove_from_connection()
        if self.active_conn == ac_path:
            old = self.dev_state
            self.dev_state = 30
            self.active_ap = "/"
            self.active_conn = "/"
            self.dev_obj.StateChanged(30, old, 39)


class FakeNMMgr(dbus.service.Object):
    def __init__(self, nm):
        super().__init__(nm.bus, NM_PATH)
        self.nm = nm

    @dbus.service.signal(PROPS_IFACE, signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    @dbus.service.method(PROPS_IFACE, in_signature="ssv", out_signature="")
    def Set(self, iface, prop, value):
        if iface == NM_IFACE and prop == "WirelessEnabled":
            self.nm.wireless_enabled = bool(value)
            if not self.nm.wireless_enabled and self.nm.active_conn != "/":
                self.nm.deactivate(self.nm.active_conn)
            self.PropertiesChanged(
                NM_IFACE, {"WirelessEnabled": dbus.Boolean(self.nm.wireless_enabled)}, []
            )

    @dbus.service.method(NM_IFACE, in_signature="ooo", out_signature="o")
    def ActivateConnection(self, conn_path, dev_path, specific_object):
        return dbus.ObjectPath(self.nm.activate(str(conn_path), str(specific_object), True))

    @dbus.service.method(NM_IFACE, in_signature="a{sa{sv}}oo", out_signature="oo")
    def AddAndActivateConnection(self, settings, dev_path, specific_object):
        conn_path = f"/org/freedesktop/NetworkManager/Settings/{self.nm.next_conn}"
        self.nm.next_conn += 1
        plain = {str(s): {str(k): v for k, v in p.items()} for s, p in settings.items()}
        self.nm.add_connection(conn_path, plain)
        sec = plain.get("802-11-wireless-security", {})
        psk = str(sec.get("psk", ""))
        ok = sec.get("key-mgmt") not in ("wpa-psk", "sae") or psk == RIGHT_PSK
        ac_path = self.nm.activate(conn_path, str(specific_object), ok)
        return (dbus.ObjectPath(conn_path), dbus.ObjectPath(ac_path))

    @dbus.service.method(NM_IFACE, in_signature="o", out_signature="")
    def DeactivateConnection(self, ac_path):
        self.nm.deactivate(str(ac_path))


class FakeBtDevice(dbus.service.Object):
    def __init__(self, bt, path, address, name, alias, paired=False, connected=False, battery=None):
        super().__init__(bt.bus, path)
        self.bt = bt
        self.path = path
        self.address = address
        self.name = name
        self.alias = alias
        self.paired = paired
        self.trusted = paired
        self.connected = connected
        self.battery = battery
        self.rssi = -50

    def props(self):
        d = {
            BT_DEVICE_IFACE: {
                "Adapter": dbus.ObjectPath(BT_ADAPTER_PATH),
                "Address": dbus.String(self.address),
                "Alias": dbus.String(self.alias),
                "Paired": dbus.Boolean(self.paired),
                "Trusted": dbus.Boolean(self.trusted),
                "Connected": dbus.Boolean(self.connected),
                "RSSI": dbus.Int16(self.rssi),
            }
        }
        if self.name is not None:
            d[BT_DEVICE_IFACE]["Name"] = dbus.String(self.name)
        if self.battery is not None:
            d[BT_BATTERY_IFACE] = {"Percentage": dbus.Byte(self.battery)}
        return d

    @dbus.service.signal(PROPS_IFACE, signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    @dbus.service.method(PROPS_IFACE, in_signature="ssv", out_signature="")
    def Set(self, iface, prop, value):
        if iface == BT_DEVICE_IFACE and prop == "Trusted":
            self.trusted = bool(value)
            self.PropertiesChanged(BT_DEVICE_IFACE, {"Trusted": dbus.Boolean(self.trusted)}, [])

    @dbus.service.method(
        BT_DEVICE_IFACE, in_signature="", out_signature="",
        async_callbacks=("reply_cb", "error_cb"),
    )
    def Pair(self, reply_cb, error_cb):
        if not self.bt.agent_path or not self.bt.agent_owner:
            error_cb(dbus.DBusException("No agent registered", name="org.bluez.Error.Failed"))
            return
        agent = self.bt.bus.get_object(self.bt.agent_owner, self.bt.agent_path)
        iface = dbus.Interface(agent, "org.bluez.Agent1")

        def on_ok():
            self.paired = True
            self.PropertiesChanged(BT_DEVICE_IFACE, {"Paired": dbus.Boolean(True)}, [])
            reply_cb()

        def on_err(err):
            error_cb(err)

        iface.RequestConfirmation(
            dbus.ObjectPath(self.path),
            dbus.UInt32(12345),
            reply_handler=on_ok,
            error_handler=on_err,
        )

    @dbus.service.method(BT_DEVICE_IFACE, in_signature="", out_signature="")
    def Connect(self):
        self.connected = True
        self.PropertiesChanged(BT_DEVICE_IFACE, {"Connected": dbus.Boolean(True)}, [])

    @dbus.service.method(BT_DEVICE_IFACE, in_signature="", out_signature="")
    def Disconnect(self):
        self.connected = False
        self.PropertiesChanged(BT_DEVICE_IFACE, {"Connected": dbus.Boolean(False)}, [])


class FakeBtAdapter(dbus.service.Object):
    def __init__(self, bt):
        super().__init__(bt.bus, BT_ADAPTER_PATH)
        self.bt = bt
        self.powered = True
        self.discovering = False

    @dbus.service.signal(PROPS_IFACE, signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    @dbus.service.method(PROPS_IFACE, in_signature="ssv", out_signature="")
    def Set(self, iface, prop, value):
        if iface == BT_ADAPTER_IFACE and prop == "Powered":
            self.powered = bool(value)
            self.PropertiesChanged(BT_ADAPTER_IFACE, {"Powered": dbus.Boolean(self.powered)}, [])

    @dbus.service.method(BT_ADAPTER_IFACE, in_signature="", out_signature="")
    def StartDiscovery(self):
        self.discovering = True
        self.bt.starts += 1
        self.PropertiesChanged(BT_ADAPTER_IFACE, {"Discovering": dbus.Boolean(True)}, [])

    @dbus.service.method(BT_ADAPTER_IFACE, in_signature="", out_signature="")
    def StopDiscovery(self):
        self.discovering = False
        self.bt.stops += 1
        self.PropertiesChanged(BT_ADAPTER_IFACE, {"Discovering": dbus.Boolean(False)}, [])

    @dbus.service.method(BT_ADAPTER_IFACE, in_signature="o", out_signature="")
    def RemoveDevice(self, path):
        p = str(path)
        dev = self.bt.devices.pop(p, None)
        if dev:
            dev.remove_from_connection()
            self.bt.InterfacesRemoved(p, [BT_DEVICE_IFACE])


class FakeBtMgr(dbus.service.Object):
    def __init__(self, bt):
        super().__init__(bt.bus, BT_MGR_PATH)
        self.bt = bt

    @dbus.service.method(
        BT_AGENT_MGR_IFACE, in_signature="os", out_signature="", sender_keyword="sender"
    )
    def RegisterAgent(self, agent_path, capability, sender=None):
        self.bt.agent_path = str(agent_path)
        self.bt.agent_cap = str(capability)
        self.bt.agent_owner = str(sender)
        self.bt.agent_regs += 1

    @dbus.service.method(BT_AGENT_MGR_IFACE, in_signature="o", out_signature="")
    def RequestDefaultAgent(self, agent_path):
        self.bt.default_agent = str(agent_path)


class FakeBlueZ(dbus.service.Object):
    def __init__(self, bus):
        self.bus = bus
        self.bus_name = dbus.service.BusName(BT_SERVICE, bus)
        super().__init__(bus, "/")
        self.agent_path = None
        self.agent_cap = None
        self.agent_owner = None
        self.default_agent = None
        self.agent_regs = 0
        self.starts = 0
        self.stops = 0
        self.adapter = FakeBtAdapter(self)
        self.mgr = FakeBtMgr(self)
        self.devices = {}
        self.add_device("dev_1", "02:00:00:00:00:01", "FakeBuds", "FakeBuds", paired=False, battery=77)
        self.add_device("dev_2", "02:00:00:00:00:02", "FakeKeys", "FakeKeys", paired=False, battery=None)
        self.add_device("dev_3", "02:00:00:00:00:03", None, "02-00-00-00-00-03", paired=False, battery=None)

    def add_device(self, key, addr, name, alias, paired=False, battery=None):
        p = f"{BT_ADAPTER_PATH}/{key}"
        self.devices[p] = FakeBtDevice(self, p, addr, name, alias, paired=paired, battery=battery)

    @dbus.service.signal(OM_IFACE, signature="oa{sa{sv}}")
    def InterfacesAdded(self, path, ifaces):
        pass

    @dbus.service.signal(OM_IFACE, signature="oas")
    def InterfacesRemoved(self, path, ifaces):
        pass

    @dbus.service.method(OM_IFACE, in_signature="", out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        objs = {
            BT_ADAPTER_PATH: {
                BT_ADAPTER_IFACE: {
                    "Address": dbus.String("02:00:00:00:00:00"),
                    "Powered": dbus.Boolean(self.adapter.powered),
                    "Discovering": dbus.Boolean(self.adapter.discovering),
                }
            }
        }
        for p, dev in self.devices.items():
            objs[p] = dev.props()
        return dbus.Dictionary(objs, signature="oa{sa{sv}}")


class TestControl(dbus.service.Object):
    """Tiny side channel so tests/bus.sh can simulate service restart and inspect state."""

    def __init__(self, bus, nm, bt):
        self.bus_name = dbus.service.BusName("org.vampire.TestControl", bus)
        super().__init__(bus, "/org/vampire/TestControl")
        self.nm = nm
        self.bt = bt

    @dbus.service.method("org.vampire.TestControl", in_signature="", out_signature="s")
    def Status(self):
        conns = sorted(self.nm.conns.keys())
        devs = sorted(self.bt.devices.keys())
        trusted = [p for p, d in self.bt.devices.items() if d.trusted]
        connected = [p for p, d in self.bt.devices.items() if d.connected]
        return (
            f"nm_conns={len(conns)} deleted={len(self.nm.deleted_conns)} "
            f"wifi={int(self.nm.wireless_enabled)} active={self.nm.active_ap} "
            f"bt_devs={len(devs)} bt_trusted={len(trusted)} bt_connected={len(connected)} "
            f"bt_regs={self.bt.agent_regs} bt_starts={self.bt.starts} bt_stops={self.bt.stops}"
        )

    @dbus.service.method("org.vampire.TestControl", in_signature="s", out_signature="")
    def RestartService(self, service_name):
        name = str(service_name)
        target = self.nm if name == NM_SERVICE else self.bt
        old = target.bus_name
        del old
        target.bus_name = None
        self.bt.bus.release_name(name)

        def reown():
            target.bus_name = dbus.service.BusName(name, target.bus)
            return False

        GLib.timeout_add(80, reown)


def main():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    nm = FakeNM(bus)
    bt = FakeBlueZ(bus)
    TestControl(bus, nm, bt)
    print("READY", flush=True)
    GLib.MainLoop().run()


if __name__ == "__main__":
    main()
