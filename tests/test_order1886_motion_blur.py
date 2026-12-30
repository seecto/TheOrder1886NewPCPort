"""Offline post-effect selection. These checks do not qualify image quality or FPS."""
import unittest
from unittest.mock import patch

import order1886 as app


class BlurSelection(unittest.TestCase):
    def test_default_and_legacy_off_list(self):
        self.assertEqual(app.post_effect_selection({}), ([], []))
        values = vars(app.argument_parser().parse_args(
            ['--motion-blur', 'off', '--disable-effects', 'depth_of_field,film_grain']))
        self.assertEqual(app.post_effect_selection(values),
                         (['motion_blur', 'depth_of_field', 'film_grain'], []))
        self.assertEqual(app.post_effect_environment(None, values), {})
        self.assertEqual(app.post_effect_selection({'disable_effects': 'motion_blur'}),
                         (['motion_blur'], []))
        with self.assertRaisesRegex(ValueError, 'conflicts'):
            app.post_effect_selection(dict(values, disable_effects='motion_blur', motion_blur_mode='auto'))
        with self.assertRaisesRegex(ValueError, 'Unknown post effect'):
            app.post_effect_selection({'disable_effects': 'typo'})

    def test_unsupported_runtime(self):
        with patch.object(app, 'runtime_identity', return_value={'build': None}):
            for mode in ('low', 'medium', 'auto'):
                with self.assertRaisesRegex(ValueError, 'matching runtime'):
                    app.post_effect_environment(None, {'motion_blur_mode': mode})
            for mode in (None, 'high', 'off'):
                self.assertEqual(app.post_effect_environment(None, {'motion_blur_mode': mode}), {})

    def test_dlss_matrix(self):
        # Widths mirror the launcher's rounded widths and its 1280 lower limit.
        with patch.object(app, 'runtime_identity', return_value={'build': {'motion_blur_scaling': True}}):
            for output, widths in [('2560x1440', (2560, 1712, 1488, 1280, 1280)),
                                   ('3840x2160', (3840, 2560, 2224, 1920, 1280))]:
                for index, width in enumerate(widths):
                    for fg in range(4):
                        settings = dict(temporal='dlss', frame_generation=fg, render_width=width,
                                        output_resolution=output, dlss_output=output if index else 'off')
                        with self.subTest(output=output, mode=index, fg=fg):
                            self.assertEqual(bool(app.dlss_output_size(settings)), bool(index))
                            self.assertEqual(app.frame_generation_environment(settings),
                                             {'ORDER1886_FG': str(fg)} if fg else {})
                            for dof in (True, False):
                                settings['disable_effects'] = '' if dof else 'depth_of_field'
                                for mode in (None, *app.MOTION_BLUR_MODES):
                                    settings['motion_blur_mode'] = mode
                                    if index and mode not in (None, 'off'):
                                        with self.assertRaisesRegex(ValueError, 'native post chain'):
                                            app.post_effect_selection(settings)
                                        continue
                                    off, added = app.post_effect_selection(settings)
                                    self.assertEqual('depth_of_field' in off, bool(index) or not dof)
                                    self.assertEqual('motion_blur' in off, bool(index) or mode == 'off')
                                    self.assertEqual('depth_of_field' in added, bool(index) and dof)
                                    self.assertEqual('motion_blur' in added, bool(index) and mode != 'off')
                                    self.assertEqual(app.post_effect_environment(None, settings),
                                                     {'ORDER1886_MOTION_BLUR': mode}
                                                     if mode in ('low', 'medium', 'auto') else {})

    def test_focus_experiment_needs_sr_and_a_matching_build(self):
        opts = dict(experimental_sr_dof=True, dlss_output='3840x2160')
        for invalid in (dict(dlss_output='off'), dict(disable_effects='depth_of_field'),
                        dict(motion_blur_mode='low')):
            with self.assertRaises(ValueError):
                app.post_effect_selection({**opts, **invalid})
        with patch.object(app, 'runtime_identity', return_value={'build': None}):
            with self.assertRaisesRegex(ValueError, 'matching runtime'):
                app.post_effect_environment(None, opts)
        with patch.object(app, 'runtime_identity', return_value={'build': {'experimental_sr_dof': True}}):
            for output in ('2560x1440', '3840x2160'):
                for fg in range(4):
                    args = app.argument_parser().parse_args([
                        '--experimental-sr-dof', '--dlss-output', output, '--temporal', 'dlss',
                        '--output-resolution', output, '--frame-generation', str(fg),
                        '--disable-effects', 'film_grain'])
                    values = vars(args)
                    self.assertEqual(app.post_effect_selection(values),
                                     (['motion_blur', 'film_grain'], ['motion_blur']))
                    self.assertEqual(app.post_effect_environment(None, values), {'ORDER1886_SR_DOF': '1'})
                    self.assertTrue(app.dlss_output_size(values))
                    self.assertEqual(app.frame_generation_environment(values),
                                     {'ORDER1886_FG': str(fg)} if fg else {})
