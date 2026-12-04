#include "linkedlist.h"

#include <pthread.h>
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

LINKEDLIST *LINKEDLIST_CREATE(void)
{
    LINKEDLIST *v = (LINKEDLIST *)malloc(sizeof(LINKEDLIST));
    if (v == NULL) {
        return NULL;
    }
    v->list = NULL;
    v->tail = NULL;
    v->node = NULL;
    v->count = 0;
    return v;
}

int LINKEDLIST_INSERT(LINKEDLIST *v, void *data)
{
    if (v == NULL) {
        return -1;
    }

    pthread_mutex_lock(&log_lock);
    LINKEDLIST_NODE *new_node = (LINKEDLIST_NODE *)malloc(sizeof(LINKEDLIST_NODE));
    if (new_node == NULL) {
        pthread_mutex_unlock(&log_lock);
        return -1;
    }

    new_node->data = data;
    new_node->next = v->list;
    v->list = new_node;
    if (v->tail == NULL) {
        v->tail = new_node;
    }
    v->count++;
    pthread_mutex_unlock(&log_lock);
    return 0;
}

void *LINKEDLIST_POPOLDEST(LINKEDLIST *v)
{
    if (v == NULL) {
        return NULL;
    }

    pthread_mutex_lock(&log_lock);
    if (v->list == NULL) {
        pthread_mutex_unlock(&log_lock);
        return NULL;
    }

    LINKEDLIST_NODE *curr = v->list;
    LINKEDLIST_NODE *prev = NULL;

    while (curr->next != NULL) {
        prev = curr;
        curr = curr->next;
    }

    void *data = curr->data;

    if (prev == NULL) {
        v->list = NULL;
        v->tail = NULL;
    } else {
        prev->next = NULL;
        v->tail = prev;
    }

    if (v->node == curr) {
        v->node = NULL;
    }

    if (v->count > 0) {
        v->count--;
    }

    free(curr);
    pthread_mutex_unlock(&log_lock);
    return data;
}

void LINKEDLIST_DESTROY(LINKEDLIST *v)
{
    LINKEDLIST_FREE(v, NULL);
}

LINKEDLIST *LINKEDLIST_REVERT(LINKEDLIST *v)
{
    if (v == NULL) {
        return NULL;
    }

    LINKEDLIST *n = LINKEDLIST_CREATE();
    if (n == NULL) {
        return NULL;
    }

    pthread_mutex_lock(&log_lock);
    LINKEDLIST_NODE *curr = v->list;
    while (curr != NULL) {
        LINKEDLIST_NODE *copy = (LINKEDLIST_NODE *)malloc(sizeof(LINKEDLIST_NODE));
        if (copy == NULL) {
            pthread_mutex_unlock(&log_lock);
            LINKEDLIST_FREE(n, NULL);
            return NULL;
        }
        copy->data = curr->data;
        copy->next = n->list;
        n->list = copy;
        if (n->tail == NULL) {
            n->tail = copy;
        }
        n->count++;
        curr = curr->next;
    }
    pthread_mutex_unlock(&log_lock);

    LINKEDLIST_RESET(n);
    return n;
}

BOOL LINKEDLIST_WALK(LINKEDLIST *v)
{
    if (v == NULL) {
        return FALSE;
    }
    if (v->node == NULL) {
        v->node = v->list;
    } else {
        v->node = v->node->next;
    }
    if (v->node == NULL) {
        return FALSE;
    }
    return TRUE;
}

void *LINKEDLIST_GET(LINKEDLIST *v)
{
    if (v == NULL || v->node == NULL) {
        return NULL;
    }
    return v->node->data;
}

void LINKEDLIST_RESET(LINKEDLIST *v)
{
    if (v == NULL) {
        return;
    }
    v->node = NULL;
}

size_t LINKEDLIST_COUNT(const LINKEDLIST *v)
{
    if (v == NULL) {
        return 0;
    }
    return v->count;
}

void LIKEDLIST_FREEOBJECT(LINKEDLIST *v, void *object, void (*freeData)(void *object, void *data))
{
    if (v == NULL) {
        return;
    }

    pthread_mutex_lock(&log_lock);
    LINKEDLIST_NODE *curr = v->list;
    while (curr != NULL) {
        LINKEDLIST_NODE *next = curr->next;
        if (curr->data != NULL && freeData != NULL) {
            (*freeData)(object, curr->data);
        }
        free(curr);
        curr = next;
    }
    v->list = NULL;
    v->tail = NULL;
    v->node = NULL;
    v->count = 0;
    pthread_mutex_unlock(&log_lock);

    free(v);
}

void LINKEDLIST_FREE(LINKEDLIST *v, void (*freeData)(void *data))
{
    if (v == NULL) {
        return;
    }

    pthread_mutex_lock(&log_lock);
    LINKEDLIST_NODE *curr = v->list;
    while (curr != NULL) {
        LINKEDLIST_NODE *next = curr->next;
        if (curr->data != NULL && freeData != NULL) {
            (*freeData)(curr->data);
        }
        free(curr);
        curr = next;
    }

    v->list = NULL;
    v->tail = NULL;
    v->node = NULL;
    v->count = 0;
    pthread_mutex_unlock(&log_lock);

    free(v);
}

void LINKEDLIST_FREEFUN(void *data)
{
    free(data);
}
