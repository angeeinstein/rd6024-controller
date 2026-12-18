# Settings: Wi-Fi

The controller joins one of up to 8 saved networks (the last one that worked first) and always keeps its own access point on, so it can be reached at http://192.168.4.1 when no network is in range.

## Add a network

1. Tap **Scan**, wait a few seconds, and tap the network. Or tap **Add network** and type its name.
2. **Personal:** type the password (8 characters or more). **Enterprise** (eduroam, company networks): choose PEAP or TTLS, type the user name and password.
3. Tap **Save and connect** and enter the admin PIN if asked.

**Connect now** switches to a saved network at once.

## The controller's own network

The access point **RD6024-xxxxxx** is always on. Its factory password is printed in the manual: change it under *Access point and name* → **Change**. *Also answer as rd6024.local* lets you open http://rd6024.local; turn it off when two controllers share a network (each is always reachable under its own name too).

| What you see | What to do |
|---|---|
| **wrong password** next to a saved network | Forget it and add it again with the right password. |
| **Wi-Fi power is lowered** | The controller's own power dipped while sending. Power it from a stronger 5 V source; full power comes back after a restart. |
| *Clock: no internet time yet* | The controller took this browser's time. It switches to internet time when it can reach it. |
| *Last disconnect* with a reason | It says why the connection dropped, e.g. the network was out of range. |
| The page stops answering after a change | The controller switched networks. Connect your phone or laptop to the same network, or to the controller’s access point. |
