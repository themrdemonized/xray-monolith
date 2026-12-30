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

## xrCore startup affinity

The engine applies a separate process-affinity policy after parsing its command
line and before filesystem/game worker creation. The detector itself remains
read-only. Process affinity constrains existing threads and future workers.

- Intel hybrid processors with distinct Windows efficiency classes retain the
  highest-performance class, including both SMT threads of each selected core.
- AMD processors with `X3D` in their CPU brand retain the largest-L3 groups when
  all cores have an unambiguous L3 mapping and the cache sizes are asymmetric.
  Cache groups are discovered dynamically; neither a CCD number nor a fixed
  cache capacity is assumed. Single-cache and symmetric-cache X3D layouts keep
  all cores.
- The selected mask is intersected with the current process mask. Empty
  intersections, ambiguous topology, API failures and multi-group systems leave
  affinity unchanged and log the reason. Multi-group hard affinity is not
  implemented; CPU Sets alone cannot guarantee exclusion on those systems.
- `-no_cpu_affinity` disables automatic selection, including when specified in
  `commandline.txt`. It is useful for performance comparisons and troubleshooting.
- The CPU-pipe helper pool sizes itself to the allowed process processors on
  single-group systems, while retaining the `-max-threads` limit.
