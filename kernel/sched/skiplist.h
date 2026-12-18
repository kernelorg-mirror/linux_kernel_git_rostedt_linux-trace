/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Skip lists for the desktop governor, from MuQSS.
 *
 * Copyright (C) 2011,2016 Con Kolivas.
 *
 * Based on the skip lists of William Pugh ("Skip Lists: A Probabilistic
 * Alternative to Balanced Trees", CACM, June 1990), with links in both
 * directions so that a node is removed without a search.
 *
 * A node is inserted in O(log n) and removed in O(levels); the first node
 * is found in O(1). Nodes with equal keys stay in the order they were
 * inserted. A node's height is drawn from a random seed with p = 1/4, and
 * the list grows by at most one level per insertion. The list's head is a
 * sentinel; the nodes are struct skiplist_node, defined in <linux/sched.h>
 * as they are embedded in task_struct. A node not on a list is all zero.
 *
 * The caller serializes all access to a list.
 */
#ifndef _KERNEL_SCHED_SKIPLIST_H
#define _KERNEL_SCHED_SKIPLIST_H

#include <linux/bitops.h>
#include <linux/string.h>

struct skiplist {
	struct skiplist_node	head;
	/* The highest level in use */
	int			level;
	unsigned int		entries;
};

static inline void skiplist_init(struct skiplist *l)
{
	for (int i = 0; i < SKIPLIST_LEVELS; i++) {
		l->head.next[i] = &l->head;
		l->head.prev[i] = &l->head;
	}
	l->head.key = U64_MAX;
	l->level = 0;
	l->entries = 0;
}

static inline void skiplist_node_init(struct skiplist_node *node)
{
	memset(node, 0, sizeof(*node));
}

static inline bool skiplist_node_queued(struct skiplist_node *node)
{
	return node->next[0];
}

/* The node with the lowest key, or NULL if @l is empty */
static inline struct skiplist_node *skiplist_first(struct skiplist *l)
{
	struct skiplist_node *node = l->head.next[0];

	return node == &l->head ? NULL : node;
}

/* Two bits of @seed per level above 0 */
static inline int skiplist_random_level(unsigned long seed)
{
	return find_first_bit(&seed, 2 * (SKIPLIST_LEVELS - 1) + 1) / 2;
}

/* Insert @node, after any node with the same key */
static inline void skiplist_insert(struct skiplist *l, struct skiplist_node *node,
				   u64 key, unsigned long seed)
{
	struct skiplist_node *update[SKIPLIST_LEVELS];
	struct skiplist_node *p = &l->head, *q;
	int k = l->level;

	do {
		while (q = p->next[k], q != &l->head && q->key <= key)
			p = q;
		update[k] = p;
	} while (--k >= 0);

	k = skiplist_random_level(seed);
	if (k > l->level) {
		k = ++l->level;
		update[k] = &l->head;
	}

	node->key = key;
	do {
		p = update[k];
		node->next[k] = p->next[k];
		p->next[k] = node;
		node->prev[k] = p;
		node->next[k]->prev[k] = node;
	} while (--k >= 0);

	WRITE_ONCE(l->entries, l->entries + 1);
}

/* Remove @node from @l, which it must be on */
static inline void skiplist_delete(struct skiplist *l, struct skiplist_node *node)
{
	int k;

	/* The levels a node is on are contiguous from 0 */
	for (k = 0; k < SKIPLIST_LEVELS && node->next[k]; k++) {
		node->prev[k]->next[k] = node->next[k];
		node->next[k]->prev[k] = node->prev[k];
	}
	skiplist_node_init(node);

	/* Drop the levels it leaves empty */
	while (l->level > 0 && l->head.next[l->level] == &l->head)
		l->level--;

	WRITE_ONCE(l->entries, l->entries - 1);
}

#endif /* _KERNEL_SCHED_SKIPLIST_H */
