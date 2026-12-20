/*
 * Minimal BSD sys/queue.h shim (SLIST/STAILQ subset) for building the
 * FreeBSD config(8) tool on a Linux host.
 */
#ifndef _SYS_QUEUE_SHIM_H_
#define _SYS_QUEUE_SHIM_H_

#define SLIST_HEAD(name, type)						\
struct name {								\
	struct type *slh_first;						\
}

#define SLIST_HEAD_INITIALIZER(head) { NULL }

#define SLIST_ENTRY(type)						\
struct {								\
	struct type *sle_next;						\
}

#define SLIST_INIT(head) do {						\
	(head)->slh_first = NULL;					\
} while (0)

#define SLIST_EMPTY(head)	((head)->slh_first == NULL)
#define SLIST_FIRST(head)	((head)->slh_first)
#define SLIST_NEXT(elm, field)	((elm)->field.sle_next)

#define SLIST_INSERT_HEAD(head, elm, field) do {			\
	(elm)->field.sle_next = (head)->slh_first;			\
	(head)->slh_first = (elm);					\
} while (0)

#define SLIST_FOREACH(var, head, field)				\
	for ((var) = SLIST_FIRST((head));				\
	    (var);							\
	    (var) = SLIST_NEXT((var), field))

#define SLIST_FOREACH_SAFE(var, head, field, tvar)			\
	for ((var) = SLIST_FIRST((head));				\
	    (var) && ((tvar) = SLIST_NEXT((var), field), 1);		\
	    (var) = (tvar))

#define STAILQ_HEAD(name, type)					\
struct name {								\
	struct type *stqh_first;					\
	struct type **stqh_last;					\
}

#define STAILQ_HEAD_INITIALIZER(head) { NULL, &(head).stqh_first }

#define STAILQ_ENTRY(type)						\
struct {								\
	struct type *stqe_next;						\
	struct type **stqe_prev;					\
}

#define STAILQ_INIT(head) do {						\
	(head)->stqh_first = NULL;					\
	(head)->stqh_last = &(head)->stqh_first;			\
} while (0)

#define STAILQ_EMPTY(head)	((head)->stqh_first == NULL)
#define STAILQ_FIRST(head)	((head)->stqh_first)
#define STAILQ_NEXT(elm, field)	((elm)->field.stqe_next)

#define STAILQ_INSERT_HEAD(head, elm, field) do {			\
	(elm)->field.stqe_next = (head)->stqh_first;			\
	if ((elm)->field.stqe_next != NULL)				\
		(elm)->field.stqe_next->field.stqe_prev =		\
		    &(elm)->field.stqe_next;				\
	else								\
		(head)->stqh_last = &(elm)->field.stqe_next;		\
	(head)->stqh_first = (elm);					\
	(elm)->field.stqe_prev = &(head)->stqh_first;			\
} while (0)

#define STAILQ_INSERT_TAIL(head, elm, field) do {			\
	(elm)->field.stqe_next = NULL;					\
	(elm)->field.stqe_prev = (head)->stqh_last;			\
	*(head)->stqh_last = (elm);					\
	(head)->stqh_last = &(elm)->field.stqe_next;			\
} while (0)

#define STAILQ_LAST(head, type, field)				\
	(STAILQ_EMPTY((head)) ?					\
	    NULL :							\
	    ((struct type *)(void *)				\
	    ((char *)((head)->stqh_last) - offsetof(struct type, field))))

#define STAILQ_FOREACH(var, head, field)				\
	for ((var) = STAILQ_FIRST((head));				\
	    (var);							\
	    (var) = STAILQ_NEXT((var), field))

#define STAILQ_FOREACH_SAFE(var, head, field, tvar)			\
	for ((var) = STAILQ_FIRST((head));				\
	    (var) && ((tvar) = STAILQ_NEXT((var), field), 1);		\
	    (var) = (tvar))

#define SLIST_REMOVE_HEAD(head, field) do {				\
	if ((head)->slh_first != NULL) {				\
		(head)->slh_first =					\
		    (head)->slh_first->field.sle_next;			\
	}								\
} while (0)

#define SLIST_REMOVE(head, elm, type, field) do {			\
	if ((elm) == (head)->slh_first)				\
		SLIST_REMOVE_HEAD((head), field);			\
	else {							\
		struct type *curelm = (head)->slh_first;		\
		while (curelm->field.sle_next != (elm))		\
			curelm = curelm->field.sle_next;		\
		curelm->field.sle_next =				\
		    curelm->field.sle_next->field.sle_next;		\
	}								\
} while (0)

#define STAILQ_REMOVE(head, elm, type, field) do {			\
	if ((elm) == (head)->stqh_first) {				\
		STAILQ_REMOVE_HEAD((head), field);			\
	} else {							\
		struct type *curelm = (head)->stqh_first;		\
		while (curelm->field.stqe_next != (elm))		\
			curelm = curelm->field.stqe_next;		\
		curelm->field.stqe_next =				\
		    curelm->field.stqe_next->field.stqe_next;		\
		if (curelm->field.stqe_next != NULL)			\
			curelm->field.stqe_next->field.stqe_prev =	\
			    &curelm->field.stqe_next;			\
		else							\
			(head)->stqh_last = &curelm->field.stqe_next;	\
	}								\
} while (0)

#define STAILQ_REMOVE_HEAD(head, field) do {				\
	if ((head)->stqh_first != NULL) {				\
		(head)->stqh_first = (head)->stqh_first->field.stqe_next; \
		if ((head)->stqh_first == NULL)			\
			(head)->stqh_last = &(head)->stqh_first;	\
		else							\
			(head)->stqh_first->field.stqe_prev =	\
			    &(head)->stqh_first;			\
	}								\
} while (0)

#endif /* _SYS_QUEUE_SHIM_H_ */
