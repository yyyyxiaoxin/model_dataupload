"""Create a source-only Windows handoff ZIP, without private settings or images."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import tempfile
import zipfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    source = Path(__file__).resolve().parent
    destination = args.out or source.parent / 'dist' / 's3_windows_latest.zip'
    destination.parent.mkdir(parents=True, exist_ok=True)
    roots = ['.gitignore', 'CMakeLists.txt', 'README.md', 'build_flash.ps1',
             'sdkconfig.defaults', 'partitions.csv', 'package.py', 'package.ps1']
    files = [source / name for name in roots]
    for directory in ['main', 'components']:
        files.extend(p for p in (source / directory).rglob('*') if p.is_file())
    files = sorted(p for p in files if '__pycache__' not in p.parts
                   and p.name not in ('test_config.h', '.component_hash')
                   and '.git' not in p.parts)
    manifest = dict(version='20261129-cloud-gateway-r10-calibration-saturation',
                    purpose='ESP32-S3 raw capture, cloud HTTP gateway and on-device TTS; no TinyML model',
                    server_url='http://8.137.118.133', private_config_included=False,
                    files={p.relative_to(source).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
                           for p in files})
    with tempfile.TemporaryDirectory(prefix='glove-firmware-package-') as temporary:
        archive = Path(temporary) / 's3_windows_latest.zip'
        with zipfile.ZipFile(archive, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as pack:
            for path in files:
                info = zipfile.ZipInfo('glove_model_test/' + path.relative_to(source).as_posix(),
                                       (2026, 11, 29, 0, 0, 0))
                info.compress_type = zipfile.ZIP_DEFLATED
                pack.writestr(info, path.read_bytes())
            pack.writestr('glove_model_test/manifest.json', json.dumps(manifest, ensure_ascii=False, indent=2))
        staged = destination.with_suffix('.tmp')
        try:
            shutil.copyfile(archive, staged)
            os.replace(staged, destination)
        finally:
            staged.unlink(missing_ok=True)
    print(json.dumps(dict(zip=str(destination), bytes=destination.stat().st_size,
                          sha256=hashlib.sha256(destination.read_bytes()).hexdigest())))


if __name__ == '__main__':
    main()
