"""Select a native host USB/PTP transport (Windows WPD or macOS/Linux PyUSB)."""
import os
import sys
from ptp_contract import check_profile


def open_native_transport(profile='auto'):
    check_profile(profile)
    if sys.platform == 'win32':
        from ptp_wpd import WpdPtp
        return WpdPtp(profile=profile)
    if sys.platform.startswith('linux') or sys.platform == 'darwin':
        if sys.platform == 'darwin':
            import usb.core
            original = usb.core.Device.is_kernel_driver_active

            def no_kernel_driver(self, interface):
                try:
                    return original(self, interface)
                except (NotImplementedError, usb.core.USBError):
                    return False

            usb.core.Device.is_kernel_driver_active = no_kernel_driver
        from ptp_usb import UsbPtp
        return UsbPtp(profile=profile)
    raise RuntimeError('Supported USB diagnostic hosts: Windows WPD, macOS/Linux PyUSB+libusb')


def open_transport():
    profile = check_profile(os.environ.get('Z8_PTP_PROFILE', os.environ.get('FENESTRA_PTP_PROFILE', 'auto')))
    return open_native_transport(profile)
