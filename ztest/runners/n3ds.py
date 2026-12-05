import os
import shutil
import tempfile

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


class N3dsEmu(Driver):
    """Runs the .3dsx in Azahar with tools/3ds/run.sh (Docker), which echoes
    the program's debug log: psyz mirrors stdout there line by line, and the
    tests end with "@t3ds exit". A loose .3dsx gets no argv and its romfs is
    read-only, so only the whole suite runs. Actual images are copied back
    from the emulated SD card."""

    target = "3ds"
    SDMC = os.path.join(".home", ".local", "share", "azahar-emu", "sdmc")

    def launch(self, args):
        extra = [a for a in args if a != "--output=plain"]
        if extra:
            fail("3ds-emu cannot pass %s: the emulator gives a .3dsx no "
                 "arguments" % " ".join(extra))
        run = self.opts.emulator_path or os.path.join(
            os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
            "..", "tools", "3ds", "run.sh")
        if not os.path.isfile(run):
            fail("run.sh not found: %s (or pass --emulator-path)" % run)
        if not os.path.isfile(self.opts.exe):
            fail("3dsx not found: %s" % self.opts.exe)
        self.out = tempfile.mkdtemp(prefix="zrunner-3ds-")
        cmd = [os.path.abspath(run), "-t", str(self.opts.timeout + 30),
               "-o", self.out, self.opts.exe]
        return self.popen(cmd, cwd=self.opts.workdir)

    def collect(self, session):
        # ztest writes them to expected/ in the working directory, sdmc:/psyz
        src = os.path.join(self.out, self.SDMC, "psyz", "expected")
        dst = os.path.join(self.opts.workdir, "expected")
        for root, _, files in os.walk(src):
            for name in files:
                if name.endswith(".actual.png"):
                    rel = os.path.relpath(os.path.join(root, name), src)
                    os.makedirs(os.path.dirname(os.path.join(dst, rel)),
                                exist_ok=True)
                    shutil.copyfile(os.path.join(root, name),
                                    os.path.join(dst, rel))
        shutil.rmtree(self.out, ignore_errors=True)
