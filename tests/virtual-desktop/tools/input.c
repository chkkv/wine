#include <ApplicationServices/ApplicationServices.h>
#include <string.h>
#include <unistd.h>
int main(int argc,char**argv){
  if(argc>=4 && !strcmp(argv[1],"click")){
    CGPoint p=CGPointMake(atof(argv[2]),atof(argv[3]));
    CGEventRef e=CGEventCreateMouseEvent(NULL,kCGEventLeftMouseDown,p,kCGMouseButtonLeft);CGEventPost(kCGHIDEventTap,e);CFRelease(e);usleep(80000);
    e=CGEventCreateMouseEvent(NULL,kCGEventLeftMouseUp,p,kCGMouseButtonLeft);CGEventPost(kCGHIDEventTap,e);CFRelease(e);
  } else if(argc>=3 && !strcmp(argv[1],"type")){
    UniChar buf[256];CFIndex n=0;for(const char*s=argv[2];*s&&n<255;s++)buf[n++]=(UniChar)*s;
    CGEventRef e=CGEventCreateKeyboardEvent(NULL,0,true);CGEventKeyboardSetUnicodeString(e,n,buf);CGEventPost(kCGHIDEventTap,e);CFRelease(e);usleep(50000);
    e=CGEventCreateKeyboardEvent(NULL,0,false);CGEventPost(kCGHIDEventTap,e);CFRelease(e);
  }
  return 0;
}
