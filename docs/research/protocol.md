# MSi2500 / MSi001 USB protocol notes

This is a working description of how the host talks to a Mirics MSi2500 USB bridge and the MSi001 tuner behind it. It's built from three things: the public Linux drivers, libmirisdr-5, and our own measurements on the reference unit (see `log.md`). Each fact says where it came from: **[K]** Linux kernel, **[L]** libmirisdr-5, **[M]** our own measurement. An item marked *open* is not understood yet.

## 1. USB identity and descriptors [M]

| Field | Value |
|---|---|
| VID:PID | `1df7:2500` (Mirics; also used by SDRplay RSP1 and generic "MSI.SDR" clones) |
| bcdUSB / bcdDevice | 0x0200 / 0x0200 |
| Device class | 0xFF/0xFF/0xFF (vendor specific) |
| String descriptors | none (iManufacturer = iProduct = iSerial = 0) |
| Configuration | 1 configuration, 1 interface, bus powered, 400 mA |
| EP0 max packet | 64 |

Interface 0 has four alternate settings:

| Alt | Endpoint | Type | wMaxPacketSize | Throughput |
|---|---|---|---|---|
| 0 | none | — | — | idle |
| 1 | 0x81 IN | isochronous, high-bandwidth | 0x1400 = 3 × 1024 | 24.576 MB/s |
| 2 | 0x81 IN | isochronous | 0x0400 = 1 × 1024 | 8.192 MB/s |
| 3 | 0x81 IN | bulk | 512 | — |

Bulk (alt 3) produced no data on the reference unit with the same start sequence that works for isochronous transfers. See log entry 2026-12-01, item 6. *Open: bulk mode may need a different enable sequence, or this clone may not implement it.*

## 2. Control requests [K][L]

All configuration uses vendor OUT requests with no data stage.

| bRequest | Name | wValue / wIndex |
|---|---|---|
| 0x40 | reset *(unused)* | |
| 0x41 | write register | see below |
| 0x42 | read register *(unused, open)* | |
| 0x43 | start streaming | 0 / 0 |
| 0x44 | download *(unused)* | |
| 0x45 | stop streaming | 0 / 0 |
| 0x46 / 0x47 | read / write EEPROM *(open)* | |
| 0x48 | read unknown *(open)* | |
| 0x49 | write GPIO *(open)* | |

The kernel uses bmRequestType 0x40 (vendor, device), and libmirisdr uses 0x42 (vendor, endpoint). Our driver uses 0x40, and the device accepts it [M].

**Register write packing.** Each write puts a 24-bit value `val` into 8-bit register `addr`. The host sends the 32-bit word `addr | val << 8` split across the two setup fields:

```
wValue = addr | (val & 0xff) << 8
wIndex = (val >> 8) & 0xffff
```

## 3. MSi2500 registers

| Reg | Use | Values seen |
|---|---|---|
| 0x00 | init | 0x000200 |
| 0x02 | init | 0x004801 |
| 0x03 | ADC clock synthesizer (integer part, divider) | see 3.1; 0x010000 = sleep |
| 0x04 | ADC clock synthesizer fraction | 20 LSBs of a 21-bit fraction |
| 0x05 | init | 0x00000c |
| 0x07 | sample packing format | 0x94 (14-bit), 0x85 (12-bit), 0xa5 (10+2 bit), 0xc94 (8-bit) |
| 0x08 | GPIO / front-end band switches | 0x006080 then 0xf380 at init; per-band words in 4.4 |
| 0x09 | pass-through to the MSi001 tuner's serial bus | 24-bit tuner word |

The init order, from [K] and confirmed working [M], is: 08←006080, 05←00000c, 00←000200, 02←004801, 08←00f380, 07←format, 04←fraction, 03←integer.

### 3.1 ADC sample clock [K][L], confirmed [M]

```
VCO     = Fs × D × 12,   D ∈ {4, 6, …, 14}, the smallest D that gives VCO ≥ 202 MHz
Fcmp    = 2 × 24 MHz = 48 MHz
N       = floor(VCO / Fcmp)
frac21  = floor(2^21 × (VCO mod Fcmp) / Fcmp)

reg3 bits: [1:0]=3  [4:2]=D/2−1  [7]=frac21 bit 20  [11:8]=N  [15:12]=format nibble  [16]=1
reg4 bits: [19:0]=frac21 bits 19..0
```

Because D tops out at 14, the slowest native rate is about 1.2 MS/s (202 MHz / 168). The driver clamps the rate to 1.3–12.096 MS/s.

*Open:* the [15:12] nibble. The kernel picks it from the sample rate (1, 5, 9 or 0xd) and libmirisdr picks it from the packing format. The two schemes match at each format's natural rates. We follow libmirisdr and measured clean streams in every format [M].

## 4. MSi001 tuner (through register 9)

Tuner words are 24 bits. Bits [3:0] select the tuner register and [23:4] carry 20 bits of data [K][L].

| Tuner reg | Purpose |
|---|---|
| 0 | mode, band, IF mode, filter bandwidth, crystal |
| 1 | gain reduction and DC calibration mode |
| 2 | RF synthesizer: fraction and integer N |
| 3 | RF synthesizer: AFC fine trim (12 bits) |
| 5 | RF synthesizer: modulus (`thresh`) and reserved bits 0x28 at [21:16] |
| 6 | DC offset tracking parameters |
| 0xd | written after tuning; bit 4 = "max bandwidth" in [L] *(open)* |
| 0xe | written first in every tune *(open: latch or reset?)* |
| 0 (whole word 0) | standby |

### 4.1 Register 0

```
[3:0]=0  [8:4]=band mode  [9]=up-convert mixer  [10]=RF synth on  [11]=AM port 2
[13:12]=IF mode (3 = zero IF, 2 = 450 kHz, 1 = 1.62 MHz, 0 = 2.048 MHz)
[16:14]=IF filter (0=200k 1=300k 2=600k 3=1.536M 4=5M 5=6M 6=7M 7=8M)
[19:17]=crystal (2 = 24 MHz)  [22:20]=IF low-power mode  [23]=VCO low-power mode
```

Band mode bits: AM 0x01, VHF 0x02, B3 0x04, B4/5 0x08, L 0x10.

### 4.2 RF synthesizer

```
LO      = f_RF + (5 × 24 MHz if the AM up-converter is on, else 0)
VCO     = LO × lo_div
Fcmp    = 4 × 24 MHz = 96 MHz
VCO/Fcmp = N + (frac + afc/4096) / thresh
```

with N ≤ 63, thresh ≤ 4095, frac < thresh, and afc < 4096.

The kernel driver reduces frac/thresh by their GCD and ignores AFC. libmirisdr adds the AFC term. **Our driver** fixes thresh at 3000 and puts the whole remainder into `frac × 4096 + afc`. In VHF (lo_div 32) that makes each frac step exactly 1 kHz and each AFC step about 0.24 Hz. This is our own approach and is not yet confirmed by measurement. *To do: measure the tuning error against a reference carrier.*

### 4.3 Register 1 (gain) [K][L]

```
[3:0]=1  [9:4]=baseband gain reduction 0..59 dB  [11:10]=AM mix-buffer reduction
[12]=mixer reduction (19 dB)  [13]=LNA reduction (24 dB, not in AM bands)
[16:14]=DC calibration mode (kernel uses 4)  [17]=DC calibration speed-up
```

Total gain in the driver's API = 102 − baseband − 19·mixer − 24·LNA.

### 4.4 Band plan (MSi3101-style boards) [L]

| From (MHz) | Mode | lo_div | Up-convert | Reg 8 word |
|---|---|---|---|---|
| 0 | AM, port 2 | 16 | yes (+120 MHz) | 0xf780 |
| 12 | AM, port 2 | 16 | yes | 0xff80 |
| 30 | AM, port 2 | 16 | yes | 0xf280 |
| 50 | VHF | 32 | no | 0xf380 |
| 108 | B3 | 16 | no | 0xfa80 |
| 250 | B3 | 16 | no | 0xf680 |
| 330 | B4/5 | 4 | no | 0xf380 |
| 960 | L | 2 | no | 0xfa80 |

libmirisdr has a separate plan and register 8 words for genuine SDRplay RSP1 boards. *Open:* what each register 8 GPIO bit switches on this board.

## 5. Sample stream

Data arrives on EP 0x81 in 1024-byte blocks, up to three per 125 µs microframe [K][M].

```
bytes 0..3    little-endian sample counter: index of the first IQ pair in this block
bytes 4..15   unknown; bytes 4..7 vary with the format and stream, bytes 8..15
              repeat from a small set of 8-byte patterns *(open)*
bytes 16..1023  1008 bytes of packed IQ
```

| Format | Reg 7 | IQ pairs per block | Packing | Max rate (3 blocks / µframe) |
|---|---|---|---|---|
| 14-bit | 0x94 | 252 | int16 LE per value, 14-bit two's complement in the low bits | 6.048 MS/s |
| 12-bit | 0x85 | 336 | I and Q as 2 × 12 bits in 3 bytes (I low) | 8.064 MS/s |
| 10+2 bit | 0xa5 | 384 | 6 × [16 groups × (8 values × 10 bits = 10 bytes) + 32-bit scale word], then 24 spare bytes | 9.216 MS/s |
| 8-bit | 0xc94 | 504 | int8 I, int8 Q | 12.096 MS/s |

In the 10+2 format, each group of 8 values has a 2-bit scale code: 0 means shift right by 2, 1 means shift right by 1, and 2 or 3 means no shift, all applied to the value placed at the top of 16 bits. This acts as block floating point and buys extra dynamic range [K][L].

**Sample counter behaviour [M].** The counter restarts near zero when START (0x43) is sent. Blocks left in the device FIFO from an earlier run arrive first, with a large counter value and possibly another format. The driver drops blocks until it sees a fresh counter (below 1,000,000). We usually see one short gap of 4k–20k samples within the first few milliseconds after START. After that, the stream has been gap-free in every test.
