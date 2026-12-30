#include "../android/app/src/main/cpp/sound.hpp"
#include <cstdio>
#include <vector>
int main(){ static Night n; std::vector<float> o(2*48000*30); for(int i=0;i<30*48;i++){ if(i%500==100) n.thrown=1; if(i%500==140) n.bite=1; if(i%500>140&&i%500<700/2) n.rush=.8f; else n.rush=0; if(i%500==360) n.land=1; if(i>700&&i%25==0) n.step=1; n.high=.6f; n.fill(&o[i*2000],1000);} FILE*f=fopen("/tmp/vrt/night.raw","wb"); fwrite(o.data(),4,o.size(),f); fclose(f); }
