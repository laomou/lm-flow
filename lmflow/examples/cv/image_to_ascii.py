"""Convert one image or video-like U8 frame to terminal ASCII."""

import lmflow
import numpy as np

graph = lmflow.Graph.from_yaml(
    """
nodes:
  - name: ascii
    kernel: ImageToAscii
    input_ports: [frame]
    output_ports: [text]
    options: {width: 40}
input_ports: [frame]
output_ports: [text]
"""
)
poller = graph.add_poller("text")
graph.start()

# Any packed U8 grayscale [h, w] or HWC [h, w, channels] frame works here,
# including RGB24 frames emitted by VideoDecode.
frame = np.zeros((12, 20, 3), dtype=np.uint8)
frame[:, :10] = 255
graph.send("frame", frame, ts=0)
graph.close_all_inputs()

packet = poller.next(timeout=5.0)
print(packet.as_str() if packet is not None else "<no output>")
graph.wait_done(timeout=5.0)
graph.close()
