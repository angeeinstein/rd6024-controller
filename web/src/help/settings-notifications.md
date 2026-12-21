# Settings: Notifications

A message on your phone when something worth knowing happens: a charge is done, a program aborted, the supply stopped answering, a protection tripped. The controller sends it itself, also while no browser is open. There are three ways, each off until you set it up:

| Way | For |
|---|---|
| **ntfy** | the free ntfy app on the phone (Android, iPhone), through ntfy.sh or your own ntfy server |
| **Webhook** | anything that takes an HTTP POST: a Home Assistant automation with a webhook trigger, Node-RED, a script |
| **MQTT** | every event on the MQTT topic `…/event` (Settings › MQTT), for a Home Assistant automation |

Browsers cannot show notifications from this page: they allow them only on HTTPS pages, and the controller serves plain HTTP on your network. The page keeps its messages at the bottom of the screen.

Every change and the test need the admin PIN.

## ntfy

1. Install the ntfy app and tap **+** to subscribe to a topic.
2. Here, tap **Make up a topic**: a name such as `rd6024-k3v9…` that nobody can guess. On ntfy.sh **anyone who knows a topic can read it**, so do not use a simple word. Subscribe to the same topic in the app.
3. Switch **ntfy on**, then **Send a test**.

The server is `https://ntfy.sh` unless you run your own (an `http://` or `https://` address, at most 190 characters, without `?` or `#`, and without a user name or password in it: the address is shown without the admin PIN, so the access token is the place for a credential). The topic has at most 64 letters, digits, `-` and `_`. An **access token** (`tk_…`, at most 128 characters) is only needed for a protected topic; it is stored on the controller and never shown again. The topic itself is shown only with the admin PIN: on ntfy.sh it is the key to your messages.

A message has the title "RD6024 (1a2b3c): Charge done", the event's sentence as its text, a priority (high for an alarm, default for a warning, low for a note) and an icon. Tapping it opens this web page while the controller is on your Wi-Fi.

## Webhook

Enter the address that receives the messages (an `http://` or `https://` address, at most 255 characters), switch the webhook on and send a test. For Home Assistant: create an automation with a **Webhook** trigger, and enter `http://<home assistant>:8123/api/webhook/<webhook id>`.

The body is JSON:

```json
{"device":"RD6024 (1a2b3c)","device_id":"1a2b3c","url":"http://192.168.1.50/","kind":"event",
 "id":17,"t_ms":1000,"utc":"2026-12-18T10:00:00Z","level":"alarm","name":"protection_tripped",
 "title":"Protection tripped","text":"OCP tripped at 2.5 A.","count":1,"dropped":0}
```

`kind` is `event`, `more` (several events folded into one, below) or `test`; `count` the number of events it stands for; `dropped` the messages lost on this channel since the last one that got through. The header `X-RD6024-Event` carries the event's name.

The address is shown only with the admin PIN: a Home Assistant webhook id is the only key to the automation.

With a **secret** (at most 128 characters), every message also carries `X-RD6024-Signature: sha256=<64 hex digits>`: the HMAC-SHA256 of the exact body, keyed with the secret. The receiver computes the same over the raw body and compares, so it knows the message came from this controller. The secret is never shown again.

## What is sent

The list under **What is sent** has every event the controller knows, in groups. On by default:

- a charge, a program or constant power that ended, aborted or could not be resumed after a restart, and an output whose "off" was not confirmed;
- auto-off fired;
- a protection tripped (OVP, OCP), the supply not answering, STOP;
- a recording stopped because the flash is full, or failed;
- **every alarm**, also one this list does not name yet.

Untick an event to stop it, tick one to add it. Bold ones differ from the default; **Back to the defaults** undoes all your choices. The list applies to ntfy and the webhook; the MQTT topic carries every event.

## Not too many messages

At most **6 messages a minute** per channel. More events within a minute are counted and go out as one message as soon as there is room: "7 more events", with the newest of them and the highest level among them.

A message that cannot be sent (no network, the server down) is tried again after 2 s, 10 s and then every minute, for up to 10 minutes. Up to 16 messages wait (for both channels together); when that is full, the oldest of the lowest level makes room. Events raised while the controller started (a charge that could not be resumed, an unknown model) are sent too, once the network is there. Nothing is lost silently: each channel counts what could not be delivered, and the next message that gets through says so ("2 earlier messages could not be delivered and were dropped."). The events list on the controller always has everything.

Under each channel: the result of the last test ("delivered", or why it failed), the last failure, and the counts since the controller started: sent, waiting, could not be delivered, folded into "more events".

## Test

**Send a test** sends "Test from RD6024: notifications reach you on this channel." through every channel that is on, ahead of anything waiting, and tries it once. Within a few seconds each channel says **delivered** or why not (for example "ntfy.sh refused it (HTTP 403): check the access token or the secret."). A test that could not be sent within 30 s counts as failed. The event list and the limit of 6 a minute do not apply to a test.

**Not tried yet:** the messages, the limits and the requests are tested on a PC; the sending in the firmware is built but has not yet run against ntfy or a real webhook. **Send a test** is the way to find out on your network.

Related: [Settings: MQTT](help:settings-mqtt) (the broker that carries `…/event`), [Getting started](help:overview) (the events list on the page itself).
