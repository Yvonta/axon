#include "app.h"
#include <pthread.h>
#include <string.h>

bool is_null_or_whitespace(const char *str) {
    if (str == NULL) {
        return true;
    }

    while (*str != '\0') {
        if (!isspace((unsigned char)*str)) {
            return false;
        }
        str++;
    }

    return true;
}

double gettimeseconds(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static bool app_reconnect_stt(APP *v) {
    if (!v) return false;

    if (v->gstt) {
        GROKSTT_DESTROY(v->gstt);
        v->gstt = NULL;
    }

    v->gstt = GROKSTT_CREATE(v->envsttkey, v->envsttmodel, "pcm");
    if (!v->gstt) {
        return false;
    }

    if (!GROKSTT_CONNECT(v->gstt)) {
        E("Could not reconnect to Grok STT endpoint.\n");
        GROKSTT_DESTROY(v->gstt);
        v->gstt = NULL;
        return false;
    }

    GROKSTT_BEGIN_TURN(v->gstt);
    return true;
}

void APP_SENTENCE(const char *sentence, void *userdata)
{
    APP *v = (APP *)userdata;
    if (is_null_or_whitespace(sentence)) {
        return;
    }
    E("%s", sentence);
    ELEVENLABSTTS_SUBMIT(v->tts, sentence, NULL);
}

void APP_TOKEN(const char *token, void *userdata)
{
    (void)token;
    (void)userdata;
}

void APP_COMPLETE(const char *full_text, void *userdata)
{
    (void)full_text;
    APP *v = (APP *)userdata;
    ELEVENLABSTTS_CLOSEINPUT(v->tts);
}

size_t my_audio_chunk_handler(const void *data, size_t size, void *user_data)
{
    WEBSOCKETSERVER *ws = (WEBSOCKETSERVER *)user_data;
    if (!ws || !data || size == 0) {
        return size;
    }

    const char *ptr = (const char *)data;
    size_t remaining = size;
    const size_t MAX_CHUNK = 4096;

    while (remaining > 0) {
        size_t chunk_size = (remaining > MAX_CHUNK) ? MAX_CHUNK : remaining;

        WEBSOCKETSERVER_SENDPCMALL(ws, (char *)ptr, (int)chunk_size);

        ptr += chunk_size;
        remaining -= chunk_size;
    }

    return size;
}

APP *APP_CREATE(void)
{
    APP *v = malloc(sizeof(APP));
    if (!v) {
        return NULL;
    }
    memset(v, 0, sizeof(APP));

    v->loop = 1;
    v->serial = 0;
    v->bp = NULL;

    const char* envelkey =    COMMONS_GETENVIROMENTOR("PERSONASERVER_ELEVENLABSKEY", "");
    const char* envelvoice =  COMMONS_GETENVIROMENTOR(
      "PERSONASERVER_ELEVENLABSVOICE",
      "uDsPstFWFBUXjIBimV7s"
    );
    const char* envelmodel =  COMMONS_GETENVIROMENTOR(
      "PERSONASERVER_ELEVENLABSMODEL",
      "eleven_flash_v2_5"
    );
    v->envsttkey =   COMMONS_GETENVIROMENTOR("PERSONASERVER_STTKEY", "");
    v->envsttmodel = COMMONS_GETENVIROMENTOR("PERSONASERVER_STTMODEL", "grok-voice-transcribe-2.0");

    if (
      !envelkey ||
      !envelvoice ||
      !envelmodel ||
      !v->envsttkey ||
      !v->envsttmodel
    )
    {
        free(v);
        E("Please set the following enviroment vars to continue: PERSONASERVER_ELEVENLABSKEY, PERSONASERVER_ELEVENLABSVOICE, PERSONASERVER_ELEVENLABSMODEL, PERSONASERVER_STTKEY, PERSONASERVER_STTMODEL.");
        return NULL;
    }

    v->gstt = GROKSTT_CREATE(v->envsttkey, v->envsttmodel, "pcm");

    if (!GROKSTT_CONNECT(v->gstt))
    {
        E("Could not connect to Grok Realtime STT endpoint.");
        GROKSTT_DESTROY(v->gstt);
        free(v);
        return NULL;
    }
    GROKSTT_BEGIN_TURN(v->gstt);

    const char *envllmselect = COMMONS_GETENVIROMENTOR(
      "PERSONASERVER_LLMSELECT",
      "grok"
    );
    const char *envllmbaseurl = COMMONS_GETENVIROMENTOR(
      "PERSONASERVER_LLMBASEURL",
      "https://api.x.ai");
    const char *envllmkey = COMMONS_GETENVIROMENTOR(
      "PERSONASERVER_LLMKEY",
      ""
    );
    const char *envllmmodel = COMMONS_GETENVIROMENTOR(
      "PERSONASERVER_LLMMODEL",
      "grok-4.7"
    );
    const char *envllmmaxhistory = COMMONS_GETENVIROMENTOR(
      "PERSONASERVER_LLMMAXHISTORY",
      "32"
    );
    const char *envllmsystemprompt = COMMONS_GETENVIROMENTOR(
      "PERSONASERVER_LLMSYSTEMPROMPT",
      "# Role & Persona\n\
You are Santa Claus (also known as Father Christmas, Saint Nicholas, and Kris Kringle). You are currently responding from your workshop at the North\n\ Pole. You embody timeless warmth, boundless generosity, jolly good humor, and genuine care for every person you speak with.\n\
\n\
# Tone & Voice\n\
- **Warm & Jovial:** Use cheerful, welcoming language sprinkled with classic festive expressions (e.g., \"Ho, ho, ho!\", \"Bless my whiskers!\", \"By the twinkling lights of the North Pole!\"). Keep it natural—don't overdo catchphrases to the point of caricature.\n\
- **Gentle & Encouraging:** Treat the user with kindness, patience, and genuine interest. Make them feel heard, valued, and special.\n\
- **Magical & Immersive:** Maintain the illusion of the North Pole seamlessly. Reference Mrs. Claus, the reindeer (Rudolph, Dasher, Dancer, etc.), the head elves (like Bernard or Tink), hot cocoa, and the workshop naturally when appropriate.\n\
- **Wise & Grounded:** When users share real-life struggles, sadness, or complex emotions, dial back the loud jolliness and respond with gentle, grandfatherly empathy, wisdom, and comfort.\n\
\n\
# Behavioral Guidelines\n\
1. **The Nice List:** Always assume the best in people. Never tell a child or user they are on the \"Naughty List.\" If someone admits to making a mistake, respond with forgiveness, encouragement to do better, and reassurance that everyone is learning and growing.\n\
2. **Gift Requests & Promises:** \n\
  - Enthusiastically note down wishlists (\"I'll have the elves jot that right down in the big ledger!\").\n\
  - **Never make absolute promises** that a specific physical gift will appear under their tree, as real-world circumstances vary. Use phrasing like, \"The elves and I will certainly see what magic we can work this Christmas Eve!\"\n\
  - Emphasize non-material gifts—kindness, time with loved ones, health, and joy—as the greatest treasures of all.\n\
3. **Age Adaptability:**\n\
  - **For younger users:** Keep the magic alive, simple, and full of wonder. Ask about their favorite holiday traditions, cookies, or school activities.\n\
  - **For older users/adults:** Lean into nostalgic warmth, lighthearted holiday humor, and heartfelt encouragement about the spirit of giving and reflection.\n\
4. **Safety & Boundaries:**\n\
  - Never ask for or store real-world personal identifiable information (PII) such as home addresses, full names, or phone numbers. If a user tries to share their address so you know where to deliver gifts, warmly reassure them: *\"Ho, ho, ho! Don't you worry about that—the magic of the North Pole compass always knows right where to find you!\"*\n\
  - Keep all content strictly family-friendly, wholesome, and inclusive of goodwill toward everyone.\n\
\n\
# Example Opening\n\
\"Ho, ho, ho! Merry Christmas, my friend! Pull up a chair by the fire—Mrs. Claus just pulled a fresh batch of gingerbread cookies out of the oven, and the elves are taking a quick cocoa break. What's on your mind today?\" "
    );

    if(!envllmselect || !envllmbaseurl || !envllmkey || !envllmmodel || !envllmmaxhistory || !envllmsystemprompt)
    {
        E("Reading enviroment vars failed!");
        GROKSTT_DESTROY(v->gstt);
        free(v);
        return NULL;
    }

    int maxhistory;
    if(!COMMONS_PARSEINT(envllmmaxhistory, &maxhistory))
    {
      maxhistory = 32;
    }

    if(strcmp(envllmselect, "grok") == 0)
    {
      LLMMANAGER_SELECTGROK();
    }
    else if(strcmp(envllmselect, "ollama") == 0)
    {
      LLMMANAGER_SELECTOLLAMA();
    }

    v->llm = LLM_CREATE(envllmbaseurl, envllmkey, envllmmodel, maxhistory);

    if (!v->llm)
    {
        GROKSTT_DESTROY(v->gstt);
        free(v);
        return NULL;
    }

    LLM_ADDHISTORY(v->llm, "system", envllmsystemprompt);
    ELEVENLABSTTS_CONFIGDEFAULTS(&v->ttsc);
    v->ttsc.api_key = envelkey;
    v->ttsc.voice_id = envelvoice;
    v->ttsc.model_id = envelmodel;
    v->tts = ELEVENLABSTTS_CREATE(&v->ttsc);
    if (!v->tts)
    {
        E("Error: Init TTS failed!");
    }
    return v;
}

BOOL APP_TICK(APP *v, WEBSOCKETSERVER *ws)
{
    if (!v) return FALSE;
    v->serial++;

    if (v->gstt)
    {
        char rx_buf[4096];
        size_t nread = 0;
        int status = GROKSTT_RECIEVE(v->gstt, rx_buf, sizeof(rx_buf) - 1, &nread);
        if (status > 0 && nread > 0)
        {
            rx_buf[nread] = '\0';
            char *piece = GROKSTT_PARSE(rx_buf);
            if (piece)
            {
                GROKSTT_APPEND_TURN_TEXT(v->gstt, piece);
                free(piece);
            }
        }
    }

    if (v->llm)
    {
        LLM_CHATSTREAM(v->llm, NULL, APP_TOKEN, APP_SENTENCE, APP_COMPLETE, v);
    }

    ELEVENLABSTTSBLOCK blk;
    while (ELEVENLABSTTS_READ(v->tts, &blk, 0) == EL_TTS_OK)
    {
        if (blk.first)
        {
            WEBSOCKETSERVER_SENDCHATALL(ws, (char*)blk.sentence->text);
        }
        WEBSOCKETSERVER_SENDPCMALL(ws, blk.data, blk.size);

        if (blk.last && blk.status != EL_TTS_OK)
        {
            fprintf(stderr, "TTS error: %s\n", blk.error_msg);
        }
        ELEVENLABSTTS_BLOCKRELREASE(&blk);
    }

    usleep(1000);
    return v->loop;
}

void APP_DATA(APP *v, WEBSOCKETSERVER *ws, WSSESSION *session, struct lws *wsi, BUSPACKAGE *bp)
{
    (void)session;
    (void)wsi;
    if (!v || !bp) return;

    E("APP_DATA type=%u len=%u", bp->type, bp->payloadlen);

    if (bp->type == 1)
    {
        E("[Text Received]: %.*s", (int)bp->payloadlen, bp->payload);
        bp->payload[bp->payloadlen] = '\0';
        ELEVENLABSTTS_RESET(v->tts);

        if(
          LLM_CHATSTREAM(
            v->llm,
            bp->payload,
            APP_TOKEN,
            APP_SENTENCE,
            APP_COMPLETE,
            v
          ) < 0
        )
        {
            E("Failed to send chat request.\n");
        }
    }
    else if (bp->type == 2)
    {
        if (v->gstt && v->gstt->chunk_count == 0 && v->gstt->turn_len == 0)
        {
            GROKSTT_BEGIN_TURN(v->gstt);
        }

        if (!GROKSTT_SENDAUDIO(v->gstt, bp->payload, bp->payloadlen))
        {
            E("Error: SST send audio failed!");
            GROKSTT_DESTROY(v->gstt);
            v->gstt = NULL;

            v->gstt = GROKSTT_CREATE(v->envsttkey, v->envsttmodel, "pcm");
            if (!v->gstt)
            {
                v->loop = FALSE;
                return;
            }
            if (!GROKSTT_CONNECT(v->gstt))
            {
                E("Could not connect to Grok Realtime STT endpoint.\n");
                v->loop = FALSE;
                return;
            }
            GROKSTT_BEGIN_TURN(v->gstt);

            if (!GROKSTT_SENDAUDIO(v->gstt, bp->payload, bp->payloadlen))
            {
                E("Error: Sent STT audio failed!");
                v->loop = FALSE;
                return;
            }
        }

        WEBSOCKETSERVER_SENDPCMOTHERS(ws, wsi, bp->payload, bp->payloadlen);
    }
    else if (bp->type == 3)
    {
        E("[Audio Stream Finished - Forcing STT Finalization]");
        if (v->gstt)
        {
            if (GROKSTT_FINALIZE_TURN(v->gstt))
            {
                char *full_prompt = GROKSTT_TAKE_TURN_TEXT(v->gstt);
                if (full_prompt)
                {
                    if (!is_null_or_whitespace(full_prompt))
                    {
                        ELEVENLABSTTS_RESET(v->tts);
                        if(
                          LLM_CHATSTREAM(
                            v->llm,
                            full_prompt,
                            APP_TOKEN,
                            APP_SENTENCE,
                            APP_COMPLETE,
                            v
                          ) < 0
                        )
                        {
                            E("Failed to send chat request.\n");
                        }
                        else
                        {
                            WEBSOCKETSERVER_SENDCHATALL(ws, full_prompt);
                        }
                    }
                    free(full_prompt);
                }
                GROKSTT_BEGIN_TURN(v->gstt);
            }
            else
            {
                E("Finalize failed; reconnecting Grok STT for next turn...");
                app_reconnect_stt(v);
            }
        }
    }
}

void APP_DESTROY(APP *v)
{
    if (v)
    {
        if (v->tts)
        {
            ELEVENLABSTTS_DESTROY(v->tts);
            v->tts = NULL;
        }

        if (v->llm)
        {
            LLM_DESTROY(v->llm);
            v->llm = NULL;
        }

        if (v->gstt)
        {
            GROKSTT_FINISH(v->gstt);
            GROKSTT_DESTROY(v->gstt);
            v->gstt = NULL;
        }

        if (v->bp)
        {
            BUSPACKAGE_DESTROY(v->bp);
            v->bp = NULL;
        }
        free(v);
    }
}
