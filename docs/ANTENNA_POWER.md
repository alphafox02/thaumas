# Powering an active antenna

Most Iridium patch antennas have a low-noise amplifier (LNA) built in, powered through the coax.
Pluto-class boards put no DC on their antenna ports, so a bias-T goes between the board and the
antenna:

- its **RF+DC** port to the antenna,
- its **RF** port to the board's receive port (see your board's page),
- its **DC** input to a power supply.

First check the antenna's supply voltage and current. Most patches take 3 to 5 V and draw 10 to 50
mA. Some want 12 V or more: those need a supply of their own, not either option below.

## Option 1: a second USB supply (simplest)

Many bias-Ts take power from a USB cable, and any other can be fed from one with a USB-to-barrel
cable. A wall adapter with two USB ports runs everything: one port powers the board, the other the
bias-T. Choose an adapter rated for both together; 2 A in total is plenty.

## Option 2: the board's own 5 V

Some boards bring their 5 V supply out on a header (your board's page says where). The bias-T can run
from it, with three precautions:

- **Put a resettable fuse in the 5 V lead**: a PTC polyfuse with a hold current of about 100 mA. A
  short in the coax or the bias-T, easy to cause while fitting a connector, would otherwise pull down
  the board's supply, which at best resets the board.
- **Power the board from a supply with headroom** (5 V, 2 A), not a computer's USB port, which the
  board alone already loads heavily.
- **Keep the load small.** The board's documentation gives the pin as 5 V but says nothing about how
  much current it can supply, so check what your antenna and bias-T draw: a typical patch LNA at
  10 to 50 mA is fine; anything much more belongs on a supply of its own (option 1). Take the
  bias-T's ground from the same header.

## Checking it

With the antenna powered and a clear view of the sky, the status page shows bursts (`i`) and IDA
frames every second. If the counts stay near zero, see [TROUBLESHOOTING.md](TROUBLESHOOTING.md).
