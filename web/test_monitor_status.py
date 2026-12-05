import unittest
from unittest.mock import patch

import server


class MonitorStatusTests(unittest.TestCase):
    def test_monitoring_returns_current_sound_including_zero(self):
        with patch.object(server.time, "time", return_value=2000):
            status = server.build_status_from_shadow({
                "modified": 2000,
                "data": {"stm": 1, "mode": 0, "monitor_active": 1, "amp": 0},
            })

        self.assertTrue(status["monitorActive"])
        self.assertEqual(status["monitorAmp"], 0)

    def test_game_preserves_last_monitor_reading_separately_from_game_sound(self):
        with patch.object(server.time, "time", return_value=2000):
            status = server.build_status_from_shadow({
                "modified": 2000,
                "data": {"stm": 1, "mode": 1, "monitor_active": 0, "amp": 82, "gameAmp": 3100,
                         "noise_events": 7, "alert": 400},
            })

        self.assertFalse(status["monitorActive"])
        self.assertEqual(status["monitorAmp"], 82)
        self.assertEqual(status["amp"], 3100)
        self.assertEqual(status["noise_events"], 7)
        self.assertEqual(status["alert"], 400)

    def test_unavailable_reading_is_not_replaced_by_game_sound_or_zero(self):
        for data, modified in (
            ({"stm": 1, "mode": 1, "gameAmp": 3100}, 2000),
            ({"stm": 0, "mode": 0, "amp": 82}, 2000),
            ({"stm": 1, "mode": 0, "amp": 82}, 1980),
        ):
            with self.subTest(data=data, modified=modified):
                with patch.object(server.time, "time", return_value=2000):
                    status = server.build_status_from_shadow({"modified": modified, "data": data})
                self.assertIsNone(status["monitorAmp"])


if __name__ == "__main__":
    unittest.main()
