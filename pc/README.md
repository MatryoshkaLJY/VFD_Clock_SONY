# Quasar-DPA PC Tools

This directory is the self-contained PC-side package for the VFD bridge.

## Files

- `codex_vfd_bridge.py` - HTTP/MQTT/BLE bridge.
- `codex_event_forwarder.py` - best-effort Codex `notify`/hook forwarder.
- `ble_vfd_client.py` - native BlueZ/Tkinter BLE VFD control GUI.
- `ble_vfd_client.html` - optional Web Bluetooth client.
- `requirements.txt` - Python dependencies for the PC tools.
- `systemd/user/*.service` - user service units.
- `install_*.sh` - service installers.

## Install Dependencies

```bash
python3 -m pip install -r requirements.txt
```

## MQTT Split Deployment

Publisher host, where Codex runs:

```bash
./install_codex_vfd_mqtt_publisher_service.sh \
  --mqtt-url 'mqtts://USER:PASS@BROKER:8883/codex/vfd/notify'
```

Subscriber host, where the BLE VFD is nearby:

```bash
./install_codex_vfd_mqtt_subscriber_service.sh \
  --mqtt-url 'mqtts://USER:PASS@BROKER:8883/codex/vfd/notify'
```

The installers write `CODEX_VFD_PC_DIR` into the service environment so this
directory can be copied elsewhere before installation.
