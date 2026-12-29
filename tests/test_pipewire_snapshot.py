#!/usr/bin/env python3
import unittest
from test_camilladsp_route import decode_graph


class PipeWireSnapshotTests(unittest.TestCase):
    def test_snapshot_and_updates_merge(self):
        nodes = decode_graph(b'[ {"id": 1, "type": "Node", "info": {"props": {"node.name": "sink"}}} ]\n'
                             b'[ {"id": 1, "info": {"state": "running"}}, {"id": 2, "type": "Port"} ]\n')
        self.assertEqual(len(nodes), 2)
        self.assertEqual(nodes[0]["info"]["props"]["node.name"], "sink")
        self.assertEqual(nodes[0]["info"]["state"], "running")

    def test_removal_is_applied(self):
        self.assertEqual(decode_graph(b'[{"id": 1, "type": "Node"}]\n[{"id": 1, "info": null}]'), [])


if __name__ == "__main__":
    unittest.main()
