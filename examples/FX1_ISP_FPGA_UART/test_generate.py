import pathlib
import subprocess
import sys
import tempfile
import unittest

APP = pathlib.Path(__file__).resolve().parent
SOURCE = APP.parent / 'FX1_ISP_Image/profile/profile.csrw'


class GeneratorTests(unittest.TestCase):
    def generate(self, source):
        with tempfile.TemporaryDirectory(dir=APP / 'build/tmp') as directory:
            root = pathlib.Path(directory)
            (root / 'profile.csrw').write_text(source)
            result = subprocess.run([sys.executable, '-B', str(APP / 'generate_iq.py'),
                                     str(root / 'profile.csrw'), str(root / 'iq.h')],
                                    text=True, capture_output=True)
            return result

    def test_unknown_register_rejected(self):
        result = self.generate(SOURCE.read_text() + '\nUNKNOWN_TUNING_REGISTER 1\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Unknown/missing', result.stderr)

    def test_incomplete_gamma_rejected(self):
        source = SOURCE.read_text().splitlines()
        index = next(i for i, line in enumerate(source) if line.startswith('GAMMA_LUT_DATA '))
        del source[index]
        result = self.generate('\n'.join(source))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('unexpected table length', result.stderr)

    def test_unrepresentable_control_rejected(self):
        source = SOURCE.read_text() + '\nCNF_CTRL 0x80\n'
        result = self.generate(source)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Unsupported bits', result.stderr)
