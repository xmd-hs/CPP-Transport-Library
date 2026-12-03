#include "CppCompat.h"
#include <cstring>
#include <iostream>
int main() {
    uint64_t value=19;
    const char *invalid[]={"","-1","+1"," 1","1 ","1x","18446744073709551616"};
    for(auto s:invalid) {
        if(transport::compat::parseUnsigned(s,std::strlen(s),&value) || value!=19)return 1;
    }
    const char *maximum="18446744073709551615";
    if(!transport::compat::parseUnsigned(maximum,std::strlen(maximum),&value) || value!=UINT64_MAX)return 2;
    if(!transport::compat::parseUnsigned("000",3,&value) || value)return 3;
    std::cout << "PASS decimal parsing C++" << __cplusplus << '\n';
}
