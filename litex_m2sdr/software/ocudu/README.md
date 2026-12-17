# OCUDU radio plugin for the LiteX-M2SDR (prototype)

OCUDU loads out-of-tree radios by name: with `device_driver: m2sdr` in the `ru_sdr` section it opens
`libocudu_radio_m2sdr.so` (searched through `LD_LIBRARY_PATH`) and calls
`ocudu::create_dynamic_radio_factory()`. This plugin implements that radio on the public `libm2sdr` API
only, so it lives here, next to the SoapySDR driver, and builds against both trees.

**Status: prototype, working.** It has been run as a 20 MHz FDD cell (1T1R, 23.04 MSPS) only.

- **TX** goes through the timed TX stream of libm2sdr (`m2sdr_tx_timed_write_fn()`), which keeps a continuous
  timed stream on its air-times as the SoapySDR driver does. A block that is already late when OCUDU hands it over
  is dropped at once: OCUDU's TX timeline only advances by the samples it transmits, and after the start (the gate
  holds the first buffer until the start time) it would otherwise stay behind for good.
- **RX** timestamps are on the sample grid. With `refclk_ppm_mode=rfic` the grid steps by one sample every few
  seconds (the board time drifts by a few ppb against the sample clock): the plugin absorbs these steps, and only
  reports lost buffers as overflows.

Measured over RF cables with 30 dB attenuators against srsUE (2026-12-17):

- 20 sessions of 20 attached, in 8 to 10 s (8 of 14 before the correction of the missed stamps in libm2sdr).
- TCP 45.5 Mbit/s DL / 52 to 57 UL, UDP 45.1 / 34.7 (45 and 35 offered), at DL MCS 24.
- At DL MCS 28 the srsUE host (Core i5-6500T) is too slow: its uplink reaches the TX gate late and is lost. The
  same happens with srsRAN Project in place of OCUDU.

In AD9361 digital loopback, the downlink is on time at least 98.9 % of the time in 20 starts of 20.

## Build

```sh
make -C ../user libm2sdr/libm2sdr.a
cmake -S . -B build -DOCUDU_SOURCE_DIR=/path/to/ocudu
cmake --build build
```

The plugin must be built with the headers of the OCUDU version that loads it. It does not link
against OCUDU (only libm2sdr, statically, with its symbols kept private).

## Run

```sh
LD_LIBRARY_PATH=$PWD/build gnb -c gnb.yml
```

```yaml
ru_sdr:
  device_driver: m2sdr
  device_args: dev=pcie:/dev/m2sdr0,refclk_ppm=stored,refclk_ppm_mode=rfic,rf_bandwidth_scale=1.75
  srate: 23.04
  tx_gain: 79        # gain in dB: attenuation = 89 - tx_gain
  rx_gain: 50
  amplitude_control:
    tx_gain_backoff: 34   # samples are 12-bit both ways, as through SoapySDR
```

OCUDU writes its downlink less than 1 ms ahead of its air-time (the limit is in its lower PHY), so a host stall of
that length empties the TX ring, whatever `tx_ring_buffers` is. On a host with an Intel GPU, keep the GPU out of
runtime suspend: see "GPU runtime power management" in the getting started chapter of the manual.

The device arguments are listed at the top of `radio_m2sdr.cpp` (`debug=1` prints a per-second RX/TX
timing report).
