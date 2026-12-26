#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#define IISDKCORE_FEATURE_FINAL final
#else
#define IISDKCORE_FEATURE_FINAL
#endif

/* Names and arrays are borrowed for this synchronous call. The first node
   describes the selected application feature, the rest its dependency catalog.
   actionable selects an execution handler or builder, respectively. */
typedef struct iisdkcore_feature_node IISDKCORE_FEATURE_FINAL {
    const char* id;
    const char* const* requires_ids;
    size_t count;
    int actionable;
} iisdkcore_feature_node;
enum iisdkcore_feature_action {
    IISDKCORE_FEATURE_PROBE, IISDKCORE_FEATURE_BUILD, IISDKCORE_FEATURE_EXECUTE
};
enum iisdkcore_feature_state {
    IISDKCORE_FEATURE_AVAILABLE, IISDKCORE_FEATURE_MISSING,
    IISDKCORE_FEATURE_INCOMPATIBLE, IISDKCORE_FEATURE_BLOCKED
};
/* Return a state for probes, zero for successful actions, -1 for failure or
   -2 for cancellation. Optional UTF-8 detail must survive until the next call.
   The host must not unwind through these callbacks. */
typedef int (*iisdkcore_feature_dispatch)(void*,int,const char*,const char**);
/* One visit per checked dependency in build order. All strings are borrowed
   only during the callback. The terminal visit uses before=current=-1 and
   supplies a status name, subject ID and diagnostic instead. */
typedef void (*iisdkcore_feature_visit)(void*,const char* status,const char* id,
    int before,int current,int buildable,int attempted,const char* detail);
/* mode: 0 inspect, 1 prepare, 2 execute. Returns zero for a delivered report
   (including operational failure), nonzero for an invalid request or ABI error. */
int iisdkcore_request_feature(const iisdkcore_feature_node* nodes,size_t count,
    int mode,void* context,iisdkcore_feature_dispatch dispatch,iisdkcore_feature_visit visit);
#ifdef __cplusplus
}
#endif
#undef IISDKCORE_FEATURE_FINAL
