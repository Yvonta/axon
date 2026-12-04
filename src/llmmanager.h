#pragma once

#include "ollama.h"
#include "grokllm.h"

typedef enum LLMMANAGERTYPEENUM {
    LLMMANAGERTYPE_GROK,
    LLMMANAGERTYPE_OLLAMA
} LLMMANAGERTYPEENUM;


typedef void (*LLMTOKENCALLBACK)(const char *token, void *userdata);
typedef void (*LLMSENTENCECALLBACK)(const char *sentence, void *userdata);
typedef void (*LLMCOMPLETECALLBACK)(const char *full_text, void *userdata);


typedef void* (*LLMFUN_CREATE)(const char*, const char*, const char*, size_t);
typedef void  (*LLMFUN_DESTROY)(void*);
typedef int   (*LLMFUN_ADDHISTORY)(void*, const char*, const char*);
typedef void  (*LLMFUN_CLEARHISTORY)(void*);
typedef int   (*LLMFUN_CHATSTREAM)(
  void*, 
  const char*, 
  LLMTOKENCALLBACK,
  LLMSENTENCECALLBACK,
  LLMCOMPLETECALLBACK,
  void*);
  
extern LLMMANAGERTYPEENUM  LLTMANAGERTYPE;  

extern LLMFUN_CREATE       LLM_CREATE;
extern LLMFUN_DESTROY 	   LLM_DESTROY;
extern LLMFUN_ADDHISTORY   LLM_ADDHISTORY;
extern LLMFUN_CLEARHISTORY LLM_CLEARHISTORY;
extern LLMFUN_CHATSTREAM   LLM_CHATSTREAM;


void LLMMANAGER_SELECTGROK();
void LLMMANAGER_SELECTOLLAMA();
