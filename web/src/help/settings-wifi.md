# Settings: Wi-Fi

The controller joins one of up to 8 saved networks (the last one that worked first) and always keeps its own access point on, so it can be reached at http://192.168.4.1 when no network is in range. Reading this page needs nothing; every change needs the admin PIN.

## What the page shows

* **Connected to:** the network the controller is on now, its signal (bars) and its IP address, or *no network*.
* **Own access point:** how many devices are connected to the controller's own network.
* **Last disconnect:** why the connection last dropped, in plain words.
* **Clock:** *internet time* when the controller has set its clock from the internet, or *no internet time yet: set from this browser* (the clock then comes from the phone or computer that opened this page).
* **Saved networks:** each with *connected now*, *last connected …* or *never connected yet*, **Connect now** and **Forget**.
* **Networks nearby:** after **Scan**, the networks the controller can see, with their signal. Tap one to add it.

## Add a network

1. Tap **Scan**, wait a few seconds (at most 15 s), and tap the network. Or tap **Add network** and type its name (up to 32 characters).
2. **Personal (password):** type the password (8 characters or more). An open network needs none. **Enterprise (user name)** (eduroam, company networks): choose PEAP or TTLS, type the user name and password; the outer identity is optional (the user name is used if it is empty).
3. Tap **Save and connect** and enter the admin PIN if asked. The controller tries the network at once.

**Connect now** switches to a saved network at once. **Forget** deletes a saved network and its password; if the controller was connected through it, it switches to another saved network or to its own access point, and this page may lose the connection.

## The controller's own network

The access point **RD6024-xxxxxx** (the last six characters are this controller's own) is always on, at http://192.168.4.1. Its factory password is `recorder123`: change it under *Access point and name* → **Change** (8 to 63 characters). Phones connected to it must then reconnect with the new password. Until it is changed, a reminder is shown here, on Settings › Device and firmware and in the **⋯** menu.

*Also answer as rd6024.local* lets you open http://rd6024.local. Turn it off when two controllers share a network: each is always reachable under its own name too (for example rd6024-1a2b3c.local, shown under *Name on the network* in Settings › Device and firmware).

| What you see | What to do |
|---|---|
| **password refused?** next to a saved network | The router refused the password check, or did not finish it, on the last tries. If the password is wrong, forget the network and add it again. A router that still holds an earlier connection of the controller (after a restart) answers the same way for a minute or two; the controller keeps trying and the mark goes away once it connects. |
| **Wi-Fi power is lowered** | The controller's own power dipped while sending. Power it from a stronger 5 V source; full power comes back after a restart. |
| *Clock: no internet time yet* | The controller took this browser's time. It switches to internet time when it can reach it. |
| *Last disconnect* with a reason | It says why the connection dropped, e.g. the network was out of range. |
| “The scan found nothing in 15 s.” | Try again; move the controller closer to the router. |
| The page stops answering after a change | The controller switched networks. Connect your phone or laptop to the same network, or to the controller’s access point. |
| http://rd6024.local does not open | Some phones and Windows setups do not resolve `.local` names. Use the IP address shown under *Connected to*. |

A configuration backup holds the names of the saved networks but not their passwords, and a restore does not add networks: add them again by hand on a new controller. See [Settings: Device and firmware](help:settings-device).
