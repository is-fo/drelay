// Program.cs -- the entry point and the exit codes.
//
// Exit codes are part of the operator protocol (`hook/tools/agent/`'s scripts read them):
//
//   0  the run completed (live: the requested time elapsed, or Ctrl+C)
//   1  bad command line, or a selftest check failed
//   2  a shared block could not be opened or was not the probe's
//   3  the movement integrator is not hooked, so a live command would be a lie
//   4  drelayState lost its magic mid-run
//   5  the probe stopped publishing frames mid-run
//
// The distinction between 2, 3 and 4 is not decoration: 2 is "the probe is not there", 3 is
// "the probe is there and cannot act", and 5 is "the probe died while the host was acting" --
// three faults with three different fixes, and a wrapper that only knew "nonzero" would send
// the operator to the wrong one.

using System;

// The probe's shared blocks are Windows-only memory-mapped files, and this host exists only
// beside that probe. Pinning the platform keeps the analyzer honest instead of suppressing it.
[assembly: System.Runtime.Versioning.SupportedOSPlatform("windows")]

namespace Drelay.DodgeHost
{
    internal static class Program
    {
        private static int Main(string[] args)
        {
            HostOptions options;
            string error;
            options = HostOptions.Parse(args, out error);
            if (error != null)
            {
                Console.Error.WriteLine(error);
                Console.Error.WriteLine();
                Console.Error.Write(HostOptions.Usage);
                return 1;
            }

            switch (options.Mode)
            {
                case "help":
                    Console.Write(HostOptions.Usage);
                    return 0;
                case "read":
                    return new DodgeLoop(options).RunRead();
                case "projread":
                    return ProjRead.Run(options);
                case "live":
                    return new DodgeLoop(options).RunLive();
                case "sim":
                    return new DodgeLoop(options).RunSim();
                case "selftest":
                    return Selftest.Run();
                default:
                    Console.Error.WriteLine(
                        "unknown mode '{0}' (read | projread | live | sim | selftest)", options.Mode);
                    Console.Error.Write(HostOptions.Usage);
                    return 1;
            }
        }
    }
}
