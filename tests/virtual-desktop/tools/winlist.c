#include <ApplicationServices/ApplicationServices.h>
#include <stdio.h>
int main(void){
  CFArrayRef a=CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID);
  for (CFIndex i=0;i<CFArrayGetCount(a);i++){
    CFDictionaryRef d=CFArrayGetValueAtIndex(a,i);
    CFStringRef own=CFDictionaryGetValue(d,kCGWindowOwnerName), name=CFDictionaryGetValue(d,kCGWindowName);
    CFNumberRef num=CFDictionaryGetValue(d,kCGWindowNumber), layer=CFDictionaryGetValue(d,kCGWindowLayer);
    CFDictionaryRef b=CFDictionaryGetValue(d,kCGWindowBounds);
    CFBooleanRef vis=CFDictionaryGetValue(d,kCGWindowIsOnscreen);
    char ob[128]="",nb[256]="",bb[128]=""; int n=0,l=0,v=0;
    if(own) CFStringGetCString(own,ob,sizeof(ob),kCFStringEncodingUTF8);
    if(name) CFStringGetCString(name,nb,sizeof(nb),kCFStringEncodingUTF8);
    if(num) CFNumberGetValue(num,kCFNumberIntType,&n);
    if(layer) CFNumberGetValue(layer,kCFNumberIntType,&l);
    if(vis && CFGetTypeID(vis)==CFBooleanGetTypeID()) v=CFBooleanGetValue(vis);
    if(b){CGRect r;CGRectMakeWithDictionaryRepresentation(b,&r);snprintf(bb,sizeof(bb),"%g,%g %gx%g",r.origin.x,r.origin.y,r.size.width,r.size.height);}
    printf("id=%d layer=%d onscreen=%d owner=%s name=%s bounds=%s\n",n,l,v,ob,nb,bb);
  }
  return 0;
}
