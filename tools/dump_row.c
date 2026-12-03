#include "gguf.h"
#include "qfmt.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc,char**argv){
    if(argc<4){fprintf(stderr,"usage: %s model tensor row\n",argv[0]);return 2;}
    GgufFile g; if(gguf_open(&g,argv[1]))return 1;
    GgufTensor*t=gguf_find(&g,argv[2]); if(!t){fprintf(stderr,"no tensor\n");return 1;}
    int K=(int)t->dims[0],M=t->nd>1?(int)t->dims[1]:1;
    QTensor q; if(qf_repack(&q,t->type,gguf_tensor_data(&g,t),M,K))return 1;
    int r=atoi(argv[3]); float*out=malloc(K*4); qf_row_f32(&q,r,out);
    for(int i=0;i<16;i++) printf("%.8g\n",out[i]);
    return 0;
}
