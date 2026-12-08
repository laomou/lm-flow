import asyncio
import gc
import unittest
import weakref

import numpy as np

import lmflow


def one_branch():
    return lmflow.Graph.from_yaml("""
nodes:
  - {kernel: PassThroughKernel, input_ports: [in], output_ports: [out]}
input_ports: [in]
output_ports: [out]
""")


def two_branches():
    return lmflow.Graph.from_yaml("""
nodes:
  - {kernel: PassThroughKernel, input_ports: [left], output_ports: [left_out]}
  - {kernel: PassThroughKernel, input_ports: [right], output_ports: [right_out]}
input_ports: [left, right]
output_ports: [left_out, right_out]
""")


async def collect(events):
    return [event async for event in events]


class TestAsyncUnsubscribe(unittest.TestCase):
    def test_poller_close_releases_queued_numpy_payload(self):
        with one_branch() as graph:
            poller = graph.add_poller("out")
            graph.start()
            source = np.arange(8, dtype=np.float64)
            source_ref = weakref.ref(source)
            graph.input("in").send(source, ts=0)
            graph.wait_until_idle(timeout=2)
            self.assertIsNotNone(source_ref())

            poller.close()
            poller.close()
            self.assertIsNone(poller.try_next())
            self.assertIsNone(poller.next(timeout=0))

            del source
            gc.collect()
            self.assertIsNone(source_ref())
            graph.close_all_inputs()
            graph.wait_done(timeout=2)

    def test_aclose_wakes_pending_anext_without_stopping_other_branch(self):
        async def scenario():
            with two_branches() as graph:
                left = graph.events("left_out")
                right = graph.events("right_out")
                pending = asyncio.create_task(left.__anext__())
                await asyncio.sleep(0.01)

                await left.aclose()
                await left.aclose()
                with self.assertRaises(StopAsyncIteration):
                    await asyncio.wait_for(pending, timeout=1)

                graph.input("right").send(7, ts=0)
                graph.close_input("right")
                received = await asyncio.wait_for(collect(right), timeout=2)
                self.assertEqual(received[0].packet.as_int(), 7)
                self.assertEqual(received[-1], lmflow.DoneEvent())

                graph.close_input("left")
                await graph.run_async(timeout=2, cancel_grace=1)

        asyncio.run(scenario())

    def test_async_with_closes_only_the_local_subscription(self):
        async def scenario():
            with two_branches() as graph:
                left = graph.events("left_out")
                right = graph.events("right_out")
                async with left:
                    graph.start()
                    graph.input("left").send(3, ts=0)
                    event = await asyncio.wait_for(left.__anext__(), timeout=2)
                    self.assertEqual(event.packet.as_int(), 3)

                with self.assertRaises(StopAsyncIteration):
                    await left.__anext__()

                graph.input("right").send(11, ts=0)
                graph.close_input("right")
                received = await asyncio.wait_for(collect(right), timeout=2)
                self.assertEqual(received[0].packet.as_int(), 11)

                graph.close_input("left")
                await graph.run_async(timeout=2, cancel_grace=1)

        asyncio.run(scenario())

    def test_cancelling_one_anext_keeps_subscription_open(self):
        async def scenario():
            with one_branch() as graph:
                events = graph.events("out")
                pending = asyncio.create_task(events.__anext__())
                await asyncio.sleep(0.01)
                pending.cancel()
                with self.assertRaises(asyncio.CancelledError):
                    await pending

                graph.input("in").send(9, ts=0)
                event = await asyncio.wait_for(events.__anext__(), timeout=2)
                self.assertEqual(event.packet.as_int(), 9)

                await events.aclose()
                graph.close_all_inputs()
                await graph.run_async(timeout=2, cancel_grace=1)

        asyncio.run(scenario())
