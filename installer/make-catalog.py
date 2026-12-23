#!/usr/bin/env python3
"""Write the unsigned support catalog for one Mac: the base M4 Mac mini.

Aurora's own make-unsigned-catalog.py insists on listing every Mac Aurora
supports. This image is meant for one, so the app must refuse the others.
"""
import argparse
import datetime
import hashlib
import json
from pathlib import Path

DEVICE = 'apple,j773g'
PROFILE = 'pve-minimal'


def digest(path):
    with path.open('rb') as stream:
        return 'sha256:' + hashlib.file_digest(stream, 'sha256').hexdigest()


def artifact(path, base):
    return {'sourceURL': f'{base}/{path.name}', 'fileName': path.name,
            'sizeBytes': path.stat().st_size}


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--delivery', type=Path, required=True)
parser.add_argument('--inputs', type=Path, required=True,
                    help="Aurora's release-inputs.template.json, for the engine revisions")
parser.add_argument('--base-url', required=True)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()

delivery = json.loads((args.delivery / 'delivery.json').read_text())
if delivery['installation_profile'] != PROFILE:
    raise SystemExit('not a ' + PROFILE + ' delivery')
payload, = args.delivery.glob(PROFILE + '-*.zip')
metadata = args.delivery / f'installer-data-{PROFILE}.json'
inputs = json.loads(args.inputs.read_text())
now = datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)

catalog = {
    'schemaVersion': 5,
    'channel': 'testing',
    'sequence': int(now.timestamp()),
    'issuedAt': now.strftime('%Y-%m-%dT%H:%M:%SZ'),
    'installer': {'minimumVersion': '0.2.0', 'latestVersion': '0.2.0',
                  'downloadURL': args.base_url + '/'},
    'models': [{
        'deviceIdentifier': DEVICE,
        'status': 'enabled',
        'asahiInstallerTag': inputs['asahi_installer_tag'],
        'asahiInstallerRevision': inputs['asahi_installer_revision'],
        'asahiInstallerDataRevision': inputs['asahi_installer_data_revision'],
        'downstreamRevision': inputs['downstream_revision'],
        'metadataDigest': digest(metadata),
        'payloadDigest': digest(payload),
        'evidenceRevision': 'pve-aurora.' + delivery['release_id'].lower(),
        'metadataArtifact': artifact(metadata, args.base_url),
        'payloadArtifact': artifact(payload, args.base_url),
        'installationProfile': PROFILE,
    }],
}
args.output.write_text(json.dumps(catalog, indent=2) + '\n')
print(f"catalog: {DEVICE}, sequence {catalog['sequence']}")
