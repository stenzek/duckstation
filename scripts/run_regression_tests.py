import argparse
import glob
import sys
import os
import subprocess
import multiprocessing
from functools import partial

def is_game_path(path:str):
    lpath = path.lower()
    for extension in ["cue", "chd", "psexe", "ps-exe", "psxgpu", "psxgpu.zst", "psxgpu.xz"]:
        if lpath.endswith("." + extension):
            return True
    return False


def get_press_args(gamepath, frames, interval, delay, buttons):
    if interval <= 0:
        return []

    # Only press one of cross/circle, since the other one usually goes back, and we'd end up looping through menus.
    if buttons is None:
        buttons = ["Start", "Circle" if "(Japan" in os.path.basename(gamepath) else "Cross"]

    args = []
    hold_frames = max(min(interval // 2, 10), 1)
    for i, frame in enumerate(range(delay, frames - hold_frames, interval)):
        button = buttons[i % len(buttons)]
        args += ["-input", "%d:1:%s:1" % (frame, button), "-input", "%d:1:%s:0" % (frame + hold_frames, button)]
    return args


def run_regression_test(runner, destdir, dump_interval, frames, renderer, cargs, press_config, gamepath):
    args = [runner,
            "-log", "Info",
            "-dumpdir", destdir,
            "-dumpinterval", str(dump_interval),
            "-frames", str(frames),
            "-renderer", ("Software" if renderer is None else renderer),
    ]
    args += cargs
    args += get_press_args(gamepath, frames, *press_config)
    args += ["--", gamepath]

    #print("Running '%s'" % (" ".join(args)))
    result = subprocess.run(args)
    if result.returncode != 0:
        print("*** %s exited with code %d" % (os.path.basename(gamepath), result.returncode))
    return (os.path.basename(gamepath), result.returncode == 0)


def run_regression_tests(runner, gamedirs, destdir, dump_interval, frames, parallel, renderer, cargs, press_config):
    paths = []
    for gamedir in gamedirs:
        paths += glob.glob(os.path.realpath(gamedir) + "/*.*", recursive=True)
    gamepaths = list(filter(is_game_path, paths))
    gamepaths.sort(key=lambda x: os.path.basename(x))

    try:
        if not os.path.isdir(destdir):
            os.mkdir(destdir)
    except OSError:
        print("Failed to create directory")
        return False

    print("Found %u games" % len(gamepaths))

    failed = 0
    if parallel <= 1:
        for game in gamepaths:
            (filename, success) = run_regression_test(runner, destdir, dump_interval, frames, renderer, cargs, press_config, game)
            failed += 0 if success else 1
    else:
        print("Processing %u games on %u processors" % (len(gamepaths), parallel))
        func = partial(run_regression_test, runner, destdir, dump_interval, frames, renderer, cargs, press_config)
        pool = multiprocessing.Pool(parallel)
        completed = 0
        for (filename, success) in pool.imap_unordered(func, gamepaths, chunksize=1):
            completed += 1
            failed += 0 if success else 1
            print("[%u%% %u/%u] %s" % ((completed * 100) // len(gamepaths), completed, len(gamepaths), filename))
        pool.close()

    if failed > 0:
        print("%u of %u games failed" % (failed, len(gamepaths)))

    return failed == 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Generate frame dump images for regression tests")
    parser.add_argument("-runner", action="store", required=True, help="Path to DuckStation regression test runner")
    parser.add_argument("-gamedir", action="append", required=True, help="Directory containing game images")
    parser.add_argument("-destdir", action="store", required=True, help="Base directory to dump frames to")
    parser.add_argument("-dumpinterval", action="store", type=int, default=600, help="Interval to dump frames at")
    parser.add_argument("-frames", action="store", type=int, default=36000, help="Number of frames to run")
    parser.add_argument("-parallel", action="store", type=int, default=1, help="Number of processes to run")
    parser.add_argument("-renderer", action="store", type=str, help="Renderer to use")
    parser.add_argument("-upscale", action="store", type=int, help="Upscale multiplier")
    parser.add_argument("-pgxp", action="store_true", help="Enable PGXP")
    parser.add_argument("-pgxpcpu", action="store_true", help="Enable PGXP CPU mode")
    parser.add_argument("-cpu", action="store", help="CPU execution mode")
    parser.add_argument("-pressdefaults", action="store_true", help="Press buttons with the default interval (120) and delay (600)")
    parser.add_argument("-pressinterval", action="store", type=int, help="Number of frames between button presses, 0 to disable")
    parser.add_argument("-pressdelay", action="store", type=int, help="Frame of the first button press, defaults to the interval")
    parser.add_argument("-pressbuttons", action="store", help="Comma-separated buttons to press in turn, defaults to Start,Cross or Start,Circle for Japanese games")

    args = parser.parse_args()
    cargs = []
    if (args.upscale is not None):
        cargs += ["-upscale", str(args.upscale)]
    if (args.pgxp):
        cargs += ["-pgxp"]
    if (args.pgxpcpu):
        cargs += ["-pgxp-cpu"]
    if (args.cpu is not None):
        cargs += ["-cpu", args.cpu]
    if (args.pressdefaults):
        args.pressinterval = 120 if args.pressinterval is None else args.pressinterval
        args.pressdelay = 600 if args.pressdelay is None else args.pressdelay
    if (args.pressinterval is None):
        if (args.pressdelay is not None or args.pressbuttons is not None):
            parser.error("-pressdelay and -pressbuttons require -pressinterval or -pressdefaults")
        args.pressinterval = 0
    press_config = (args.pressinterval,
                    args.pressinterval if args.pressdelay is None else args.pressdelay,
                    None if args.pressbuttons is None else args.pressbuttons.split(","))

    renderer_map = {
        "d3d11": "D3D11",
        "d3d12": "D3D12",
        "opengl": "OpenGL",
        "vulkan": "Vulkan",
        "metal": "Metal",
        "software": "Software",
    }
    if args.renderer is None:
        pass
    elif args.renderer.lower() in renderer_map:
        args.renderer = renderer_map[args.renderer.lower()]
    else:
        print("Unknown renderer '%s'" % args.renderer)
        sys.exit(1)

    if not run_regression_tests(args.runner, args.gamedir, os.path.realpath(args.destdir), args.dumpinterval, args.frames, args.parallel, args.renderer, cargs, press_config):
        sys.exit(1)
    else:
        sys.exit(0)

