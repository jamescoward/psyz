import os

from .base import Driver, fail


class N3dsHw(Driver):
    """Sends the .3dsx to a 3DS running the Homebrew Launcher with 3dslink and
    reads its stdout back (3dslink -s). ZTEST_3DS_ADDRESS, the console's IP
    address, skips the broadcast discovery. Files the tests write stay on
    the SD card."""

    target = "3ds"

    def launch(self, args):
        link = self.executable("3dslink")
        if not os.path.isfile(self.opts.exe):
            fail("3dsx not found: %s" % self.opts.exe)
        cmd = [link, "-s"]
        address = os.environ.get("ZTEST_3DS_ADDRESS")
        if address:
            cmd += ["-a", address]
        cmd += [os.path.abspath(self.opts.exe)]
        if args:
            cmd += ["--"] + args
        return self.popen(cmd, cwd=self.opts.workdir)
