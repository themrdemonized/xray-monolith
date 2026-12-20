# HybridDetect topology queries

Detection-only adaptation of Intel's [HybridDetect](https://github.com/GameTechDev/HybridDetect),
revision `631d4756dd938894b2e0b85acab2882e4ef7ee65` (MIT license).
The upstream project is archived.

This subset retains the Windows logical-processor, CPU-set and cache enumeration
approach. It uses `GetLogicalProcessorInformationEx` and
`GetSystemCpuSetInformation`, with buffer-size retries, record validation,
64-bit masks and processor-group-aware records. On Windows 10 1903, the cache
record's reserved group-count field is zero; that represents the single
`GroupMask`. Newer systems can return multiple cache group masks.

Thread scheduling, affinity setters, priority setters, power-management helpers,
frequency sampling and per-processor CPUID sampling are deliberately omitted.
Enumeration never changes affinity, including temporarily.

The xrCore wrapper interprets relative Windows efficiency classes as estimated
Intel P/E groups only when Intel advertises hybrid support and Windows reports
distinct classes. An unavailable or uniform class layout leaves P/E counts
unknown. These classes do not distinguish E-cores from low-power E-cores.

L3 records describe shared caches, not a per-core allocation. Unequal L3 sizes
identify asymmetric cache groups, but do not by themselves prove the presence
of AMD 3D V-Cache. Single-CCD and symmetric X3D configurations remain valid.

Run the standalone query, classification and affinity-preservation tests with
`./tests/run_cpu_topology_tests.ps1` from the repository root.
