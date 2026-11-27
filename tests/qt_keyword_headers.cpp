// Qt may define these keywords before an application includes SDK headers.
// Keep the SDK independent of Qt while testing that common inclusion order.
#define slots
#define signals public
#include <iiSDKCore>
#include <iiSDKCore/Runtime/LiveStream.h>
#include <iiSDKCore/Runtime/QueryStream.h>
#if !defined(slots) || !defined(signals)
#error "iiSDKCore headers must preserve the consumer's keyword macros"
#endif
int main() { return 0; }
