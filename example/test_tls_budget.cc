#include "TlsBufferBudget.h"
#include <memory>
int main(){
    auto budget=std::make_shared<transport::middleware::TlsBufferBudget>(1024);
    auto first=budget->acquire(768);if(!first || budget->used()!=768)return 1;
    if(budget->acquire(257) || budget->rejected()!=1 || budget->used()!=768)return 2;
    auto second=budget->acquire(256);if(!second || budget->used()!=1024)return 3;
    first.reset();if(budget->used()!=256)return 4;
    auto replacement=budget->acquire(768);if(!replacement)return 5;
    second.reset();replacement.reset();if(budget->used()!=0)return 6;
}
