Waveshare ESP32-P4-NANO + 3.4inch DSI round LCD (C), JD9365 + GT928.

# build trigger 2241

- Built with fork-local custom emote pack (xzcustom-500, 21 animated GIFs 500x500).
- Default theme flipped to dark (black bg / white text) for owner.
- Camera (OV5647 MIPI CSI) ported from esp32-p4-nano: InitializeCamera + GetCamera + OV5647 sdkconfig
- A/B test: noswap variant for green image
- Final camera config: no ENDIANNESS_SWAP (owner-verified colors OK)
