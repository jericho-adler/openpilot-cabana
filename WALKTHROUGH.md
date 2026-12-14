# Finding a signal: walkthrough

Cabana can tell you which bits carry a signal you don't know yet: the brake switch, the steering angle, a button. You record what the bus does on its own, then do one thing in the car, and Cabana shows what else changed. Guided Capture goes a step further and walks you through each item with prompts, then finds the signal for you.

You can follow every step now, without a car. `--pretend-car` plays a pretend car whose driver does what the tools ask.

## 1. Start it

```bash
./cabana --pretend-car
```

![The window when it opens, with four numbered areas](docs/walkthrough/1-window.png)

1. **Tools** holds Guided Capture (step 5).
2. **Find a signal.** The two buttons that do most of the work, and a line that says what to do next.
3. **Messages.** Every message on the bus. The **New** column fills in while you watch for changes.
4. **Bits** of the message you click.

## 2. Find the brake switch

First Cabana learns what changes on its own. Then you do one thing, and it shows what else changed.

1. Press **1 · Record baseline** and wait about three seconds. Don't touch anything in the car. Counters, checksums and noise all move now, so they are left out later.
2. Press **2 · Watch for changes**, then press the brake. The pretend driver presses it for you two seconds later.

![Message 0x1C0 at the top of the list with 1 in the New column, and its new bit ringed](docs/walkthrough/2-watch.png)

1. The message that reacted moves to the top of the list. **New** is how many of its bits changed only while you were watching.
2. Click it. The bit with the cyan ring is the one that reacted: the brake switch. A short line under a bit means it changed during the baseline; that's the counter in byte 2 here.

## 3. Make it a signal

Drag a little inside the ringed bit (or across several bits for a longer signal). Cabana adds a signal called `NEW_SIGNAL_1` and plots it in the Signals list.

![The new signal, renamed and charted](docs/walkthrough/3-signal.png)

1. The bit is now part of a signal.
2. Open the signal with the arrow on its left and click its name to rename it, here `brake_pressed`.
3. The chart button on the right of the signal opens a chart. These are the pretend driver's presses.

## 4. Signals of more than one bit

A number such as the steering angle takes several bits in a row. You find it the same way (baseline, watch, turn the wheel), and a whole run of bits gets the cyan ring.

To try it with the pretend car, press **Reset** so it drives again, then click message `0xC8`. Its bytes 1 and 2 are changing all the time.

![Message 0xC8 with the steering angle marked, named and charted](docs/walkthrough/4-steering.png)

1. Drag from the first bit of byte 1 to the last bit of byte 2. With the default drag setting, dragging forward like this makes a big-endian signal and dragging backward a little-endian one.
2. Name it `steering_angle` and tick **Signed**, because the value goes below zero. **Factor** and the unit (under Extra Info) turn the raw number into a real one: 0.1 and `deg` for this car.
3. The chart follows the signal live. The flat stretch is the baseline and the watching, when the pretend car held still.

A real signal moves smoothly. If the chart jumps about, move the signal by a bit or two, change its size, or switch the byte order.

The colour behind each byte is Cabana's own guess at what it is: green when it counts up, red when it counts down, yellow when it toggles, purple when it looks like noise.

## 5. Let Guided Capture walk you through it

**Tools → Guided Capture...** does steps 2 to 4 for you, one item at a time: steering angle, blinkers, brake, accelerator, blind spots, regenerative braking, the steering-wheel buttons, and anything you add with **Add custom...**.

![The list of items, with Brake mapped](docs/walkthrough/5-guided-items.png)

1. An item shows as **Mapped**, with its live value, once a signal with its name exists in the DBC.
2. Pick an item and press **Record**.

Cabana then tells you what to do in large text, with a countdown and the system bell at each step: hands off for five seconds, then the action three times with a pause after each. For things you can't time, such as a blind-spot light coming on, it waits for you to press **Next** (or the space bar).

![A step of the Brake capture](docs/walkthrough/6-guided-step.png)

When the last step ends, Cabana goes through the recording and lists what followed your steps, best match first: a bit that is set in every "do" step and clear in every "rest" step, a bit that blinks only in the "do" steps (indicator lamps), or a number that moves away from its resting value in every "do" step (pedals, steering). The picture shows each match across the recording, with the "do" steps shaded.

![What Find signal found in the Brake capture](docs/walkthrough/7-guided-result.png)

1. **Save** adds the match to the DBC under the item's name. **Show** opens its message.

With the pretend car the driver presses the brake in every "do" step, whatever the item, so try it on **Brake**.

Each capture is saved in a `guided` folder inside your live-stream log folder (`~/cabana_live_stream/guided` unless you changed it in Settings): a candump `.log` with every frame and a `.json` with each step, when it began and ended, the signals already mapped, and a description of the file format. If nothing fits, those two files are everything someone else, a person or an AI agent, needs to decode the item. Cabana opens the `.log` again under **File → Open Stream...**.

## 6. Keep your work

**File → Save DBC** writes the signals you made, and **Edit → Undo** takes back any of them, Guided Capture's **Save** included.

## 7. With a real car

Start Cabana on the bus instead of the pretend car:

```bash
./cabana --panda                 # a comma panda over USB
./cabana --socketcan can0        # any SocketCAN interface
./cabana --zmq 192.168.1.10      # a comma device on the network
```

A few things make the difference between a clear answer and a confusing one:

- Do **one** action per hunt, then **Reset**. Two actions in one hunt ring the bits of both.
- Do the action three times, about a second each, with a pause in between. A bit that follows all three is the one; a bit that changed once is probably a coincidence.
- Tick **Mute Defined** in the message list to leave out bits that already belong to a signal. Muted bits never count as new.
- Some signals only travel while driving (blind spot, regenerative braking). Record those with someone else at the laptop.
- Nothing at all usually means the signal isn't on this bus. Try once more, then look on another bus.

Find a Signal also works on a recorded route: press **Record baseline** while a quiet stretch plays and **Watch for changes** before the moment you are after. Guided Capture needs a live source, since it times your actions.
