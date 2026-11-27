#include <iiSDKCore/Runtime/Value.h>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <locale>
#include <stdexcept>
#include <string>

namespace {
using namespace ii::runtime;

void check(bool condition,const char* message) {
    if (!condition) throw std::runtime_error(message);
}

// A deterministic non-classic locale avoids an installed locale dependency.
struct CommaDecimal final : std::numpunct<char> {
    char do_decimal_point() const override { return ','; }
};

struct ScopedLocale final {
    std::locale previous=std::locale::global(std::locale(std::locale::classic(),new CommaDecimal));
    ~ScopedLocale() { std::locale::global(previous); }
};

template<class T> void check_error(const char* text,CastErrorCode code) {
    const auto result=value_cast<T>(DynamicValue(std::string(text)));
    check(!result && result.error().code==code && result.error().source==typeid(std::string) &&
          result.error().target==typeid(T),"decimal error preserves its category and types");
}

// The same contract is exercised against the selected backend and against
// a separate build of Value.cpp with both floating charconv features off.
template<class T> void round_trips() {
    using Numbers=std::numeric_limits<T>;
    check(value_cast<T>(DynamicValue(std::string("1.25"))) == T(1.25),"decimal point ignores the global locale");
    check(value_cast<std::string>(DynamicValue(T(1.25))) == "1.25","formatter uses the classic decimal point");
    for (const auto value:std::array{T(-0.0),T(0.1),Numbers::lowest(),Numbers::min(),
                                    Numbers::denorm_min(),Numbers::max()}) {
        const auto text=value_cast<std::string>(DynamicValue(value));
        check(text.has_value(),"finite float can be formatted");
        const auto parsed=value_cast<T>(DynamicValue(*text));
        check(parsed && *parsed==value && std::signbit(*parsed)==std::signbit(value),
              "finite boundaries round-trip with their sign");
    }
    const auto zero=value_cast<T>(DynamicValue(std::string("-0e10000")));
    check(zero && *zero==T(0) && std::signbit(*zero),"a zero significand preserves negative zero with a huge exponent");
    for (const auto* text:{"", " 1.25", "+1.25", "1,25", "1e", "0x1p-1", "inf", "nan"})
        check_error<T>(text,CastErrorCode::invalid_text);
    for (const auto* text:{"1e10000", "-1e10000", "1e-10000", "-1e-10000"})
        check_error<T>(text,CastErrorCode::out_of_range);
}
}

int main() {
    try {
        const ScopedLocale locale;
        round_trips<float>();
        round_trips<double>();
        check_error<long double>("1.25",CastErrorCode::unsupported);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
