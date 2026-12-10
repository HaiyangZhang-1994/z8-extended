"""Shared host identities and FXP2 transaction bounds for Nikon Z8 NoFenestra; no device access."""
import re

PROFILES = {
    'zr-c110': (('ZR',), ('1.10', 'V1.10')),
    'z8-c311': (
        ('Z 8', 'Z8'),
        ('3.11', 'V3.11', '4.06', 'V4.06', '4.07', 'V4.07', '4.08', 'V4.08', '4.09', 'V4.09',
         '4.10', 'V4.10', '4.11', 'V4.11', '4.12', 'V4.12', '4.13', 'V4.13', '4.14', 'V4.14', '4.15', 'V4.15', '4.16', 'V4.16'),
    ),
    'z9-c532': (('Z 9', 'Z9'), ('5.32', 'V5.32')),
}


def check_profile(profile):
    if profile not in ('auto', *PROFILES):
        raise ValueError('PTP profile must be auto or one of: ' + ', '.join(PROFILES))
    return profile


def identify(model, version, profile='auto'):
    check_profile(profile)
    for name, (models, versions) in PROFILES.items():
        if model in models and version in versions and profile in ('auto', name):
            return name
    raise ValueError(f'PTP model/firmware differs from selected profile: model={model!r} version={version!r}')


def nikon_interface(path):
    return bool(re.search(r'VID_04B0&PID_[0-9A-F]{4}(?:[&#\\]|$)', path.upper()))


def validate_transfer(opcode, params, payload, maximum):
    params = tuple(params)
    if (not isinstance(opcode, int) or len(params) > 5 or
            any(type(n) is not int or not 0 <= n < 1 << 32 for n in params)):
        raise ValueError('PTP parameters')
    if payload is not None:
        if opcode != 0x95e1 or maximum != 0 or not 32 <= len(payload) <= 1056:
            raise ValueError('invalid FXP2 submit')
    elif (opcode not in (0x95e0, 0x95e2, 0x95e3) or
          type(maximum) is not int or not 1 <= maximum <= 1056):
        raise ValueError('invalid FXP2 read')
    return params
