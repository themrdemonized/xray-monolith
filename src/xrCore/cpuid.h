#ifndef _INC_CPUID
#define _INC_CPUID

#define _CPU_FEATURE_MMX 0x0001
#define _CPU_FEATURE_SSE 0x0002
#define _CPU_FEATURE_SSE2 0x0004
#define _CPU_FEATURE_3DNOW 0x0008

#define _CPU_FEATURE_SSE3 0x0010
#define _CPU_FEATURE_SSSE3 0x0020
#define _CPU_FEATURE_SSE4_1 0x0040
#define _CPU_FEATURE_SSE4_2 0x0080

#define _CPU_FEATURE_MWAIT 0x0100
#define _CPU_FEATURE_HTT 0x0200

// Windows-visible hardware topology. P/E counts are OS efficiency-class
// estimates and are valid only when intel_core_classes_available is true.
// Keep this structure trivial: _cpuid() zero-initializes _processor_info.
struct _processor_topology_info
{
    bool cores_available;
    bool cpu_sets_available;
    bool l3_available;
    bool intel_hybrid;
    bool intel_core_classes_available;
    bool asymmetric_l3;

    unsigned int n_groups;
    unsigned int n_cores;
    unsigned int n_threads;
    unsigned int n_p_cores;
    unsigned int n_p_threads;
    unsigned int n_e_cores;
    unsigned int n_e_threads;
    unsigned int n_l3_caches;
    unsigned int min_l3_bytes;
    unsigned int max_l3_bytes;
};

struct _processor_info
{
    char v_name[13];     // vendor name
    char model_name[49]; // Name of model eg. Intel_Pentium_Pro

    unsigned char family;   // family of the processor, eg. Intel_Pentium_Pro is family 6 processor
    unsigned char model;    // model of processor, eg. Intel_Pentium_Pro is model 1 of family 6 processor
    unsigned char stepping; // Processor revision number

    unsigned int feature; // processor Feature ( same as return value).

    unsigned int n_cores;   // number of available physical cores
    unsigned int n_threads; // number of available logical threads

    unsigned long long affinity_mask; // current process mask (single-group view)

    _processor_topology_info topology;
};

int _cpuid(_processor_info*);

namespace CPU
{
    void DetectTopology(_processor_info& processor);
    void LogTopology(const _processor_info& processor);
    void ApplyAffinity(_processor_info& processor, bool disabled = false);
    unsigned GetProcessThreadCount(); // zero if a single-group mask is unavailable
}

#endif
