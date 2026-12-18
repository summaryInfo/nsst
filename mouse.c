/* Copyright (c) 2019-2022,2025-2026, Evgeniy Baskov. All rights reserved */

#include "feature.h"

#include "config.h"
#include "input.h"
#include "mouse.h"
#include "poller.h"
#include "screen.h"
#include "term.h"
#include "time.h"
#include "window.h"

#include <limits.h>
#include <stdbool.h>
#include <string.h>

#define SEL_INIT_SIZE 32
#define CSI "\233"

#define foreach_segment_indexed(seg, idx, head) \
    ssize_t idx = 0; for (struct segment *seg = (head)->segs; seg < (head)->segs + (head)->size ? (idx += seg->offset, 1) : 0; idx += seg->length, seg++)


static inline struct segments *seg_head(struct selection_state *sel, struct line *line) {
    /* First pointer is always 0,
     * so we don't have to perform
     * addition checks */
    return sel->seg[line->selection_index];
}

static inline void free_segments(struct selection_state *sel, struct segments *head) {

    /* Here we need to offset all selection below current by one
     * to keep selected lines heads continuous.
     * FIXME Make heads be organized in double linked list */

    struct segments **phead = sel->seg + head->line->selection_index;
    struct segments **end = sel->seg + sel->seg_size;

    head->line->selection_index = SELECTION_EMPTY;

    while (++phead < end) {
        *(phead - 1)  = *phead;
        (*phead)->line->selection_index--;
    }

    sel->seg_size--;
    free(head);
}

#define SEGS_INIT_SIZE 2

static inline struct segments *alloc_head(struct selection_state *sel, struct line *line) {
    adjust_buffer((void **)&sel->seg, &sel->seg_caps, sel->seg_size + 2, sizeof *sel->seg);
    struct segments *head = xalloc(sizeof *head + sizeof *head->segs * SEGS_INIT_SIZE);

    head->line = line;
    head->size = 0;
    head->caps = SEGS_INIT_SIZE;
    head->new_line_flag = 1;

    size_t index = sel->seg_size++;
    for (;;) {
        struct segments *segx = sel->seg[index - 1];
        if (!segx || segx->line->seq < line->seq) break;
        sel->seg[index] = segx;
        struct line *segline = segx->line;
        assert(segline->selection_index == index - 1);
        segline->selection_index = index;
        index--;
    }

    sel->seg[index] = head;
    line->selection_index = index;

    return head;
}

static inline void adjust_head(struct selection_state *sel, struct segments **phead, ssize_t inc) {
    struct segments *head = *phead;
    if (head->size + inc > head->caps) {
        ssize_t new_caps = MAX(4 * head->caps / 3, head->size + inc);
        ssize_t idx = head->line->selection_index;
        ssize_t old_size = sizeof *head + head->caps * sizeof *head->segs;
        ssize_t new_size = sizeof *head + new_caps * sizeof *head->segs;
        head = xrealloc(head, old_size, new_size);

        *phead = sel->seg[idx] = head;
        head->caps = new_caps;
    }
}

#define SNAP_RIGHT INT16_MAX

static void append_segment(struct selection_state *sel, struct line *line, ssize_t x0, ssize_t x1) {
    struct segments *head = seg_head(sel, line);

    x0 = MIN(line->size, x0);
    if (x1 > line->size) x1 = SNAP_RIGHT + x0;

    if (!head && !(head = alloc_head(sel, line))) return;

    struct segment *x0_seg = NULL;
    ssize_t x0_idx = 0;
    foreach_segment_indexed(seg, x_i, head) {
        if (!x0_seg) {
            /* If we have found x0 inside the segment,
             * we will extend it if needed */
            if (x_i + seg->length >= x0) {
                assert(x_i - seg->offset >= 0);
                assert(x_i - seg->offset <= x0);
                if (x_i > x0) {
                    seg->offset -= (x_i - x0);
                    seg->length += (x_i - x0);
                    x_i = x0;
                }
                x0_seg = seg;
                x0_idx = x_i;
                /* Check if we don't need to update the segment */
                if (x_i + seg->length >= x1) return;
            }
        } else {
            if (x_i > x1) {
                assert(x_i - seg->offset < x1);
                assert(seg == x0_seg + 1);
                seg->offset = (x_i - x1);
                x0_seg->length = x1 - x0_idx;
                /* We have to delete segments [x0_seg + 1, seg) */
                if (seg > (x0_seg + 1)) {
                    memmove(x0_seg + 1, seg, ((head->segs + head->size) - seg) * sizeof *seg);
                    head->size -= seg - (x0_seg + 1);
                }
                return;
            } else if (x_i + seg->length >= x1) {
                /* Extend the current segment */
                if (seg->length == SNAP_RIGHT)
                    x0_seg->length = SNAP_RIGHT;
                else
                    x0_seg->length = x_i + seg->length - x0_idx;
                /* We have to delete segments [x0_seg + 1, seg] */
                if (seg != head->segs + head->size - 1) {
                    memmove(x0_seg + 1, seg + 1, (head->segs + head->size - (seg + 1)) * sizeof *seg);
                    head->size -= seg - (x0_seg + 1) + 1;
                }
                return;
            }
        }
    }

    if (x0_seg) {
        x0_seg->length = x1 - x0_idx;
        return;
    }

    assert(x_i < x0 || !x_i);
    adjust_head(sel, &head, 1);
    head->segs[head->size++] = (struct segment) {x0 - x_i, x1 - x0 };
}

void selection_concat(struct selection_state *sel, struct line *dst, struct line *src) {
    struct segments *src_head = seg_head(sel, src);
    struct segments *dst_head = seg_head(sel, dst);

    if (!src_head) {
        if (!dst_head) return;

        foreach_segment_indexed(seg, last_i, dst_head);
        if (last_i < SNAP_RIGHT) return;

        assert(dst_head->segs[dst_head->size - 1].length == SNAP_RIGHT);
        dst_head->segs[dst_head->size - 1].length = dst->size - (last_i - SNAP_RIGHT);
        return;
    }

    if (!dst_head) {
        dst->selection_index = src->selection_index;

        src->selection_index = SELECTION_EMPTY;
        if (src_head->size)
            src_head->segs[0].offset += dst->size;

        src_head->line = dst;
        return;
    }

    assert(dst->selection_index + 1 == src->selection_index);

    size_t offset = 0;
    foreach_segment_indexed(seg, last_i, dst_head);

    if (last_i >= SNAP_RIGHT) {
        assert(dst_head->segs[dst_head->size - 1].length == SNAP_RIGHT);
        assert(dst->size - (last_i - SNAP_RIGHT) >= 0);

        dst_head->segs[dst_head->size - 1].length = dst->size - (last_i - SNAP_RIGHT);
        last_i = dst->size;
    }

    assert(last_i <= dst->size);

    /* Merge adjacent */
    if (src_head->size && !src_head->segs->offset && last_i == dst->size) {
        dst_head->segs[dst_head->size - 1].length = MIN(SNAP_RIGHT,
                src_head->segs[0].length + dst_head->segs[dst_head->size - 1].length);
        src_head->size--;
        offset = 1;
    }

    /* Append tail */
    if (src_head->size) {
        adjust_head(sel, &dst_head, src_head->size);
        memcpy(dst_head->segs + dst_head->size,
               src_head->segs + offset,
               src_head->size * sizeof *src_head->segs);

        /* NOTE dst width computation should be compatible with one in line_concat().
         * Also, this does not change if first segment was merged. */
        dst_head->segs[dst_head->size].offset += dst->size - last_i;
        dst_head->size += src_head->size;
    }

    free_segments(sel, src_head);
}

void selection_split(struct selection_state *sel, struct line *line, struct line *tail) {
    /* Left line is the old one that contains selected fragments. */

    struct segments *head = seg_head(sel, line);
    if (!head) return;

    head->line = line;

    ssize_t keep = 0;
    struct segment *hanging = NULL;
    foreach_segment_indexed(seg, idx, head) {
        if (idx + seg->length <= line->size) {
            keep = seg - head->segs + 1;
            continue;
        }

        if (idx < line->size) {
            append_segment(sel, tail, 0, idx + seg->length - line->size);
            hanging = seg;
            keep = seg - head->segs + 1;
        } else {
            append_segment(sel, tail, idx - line->size, idx + seg->length - line->size);
        }
    }

    if (hanging) hanging->length = SNAP_RIGHT;

    head->size = keep;

    if (!keep) {
        free_segments(sel, head);
        if (sel->seg_size <= 1 && sel->state != state_sel_pressed)
            selection_clear(sel, true);
    }
}

void selection_relocated(struct selection_state *sel, struct line *line) {
    struct segments *head = seg_head(sel, line);
    if (!head) return;

    head->line = line;

    foreach_segment_indexed(seg, idx, head) {
        if (idx + seg->length > line->size) {
            if (idx <= line->size)
                seg++->length = SNAP_RIGHT;
            head->size = seg - head->segs;
            break;
        }
    }
}

void selection_clear(struct selection_state *sel, bool force) {
    if (sel->state == state_sel_none ||
        (!force && sel->state == state_sel_pressed)) return;

    line_handle_remove(&sel->start);
    line_handle_remove(&sel->end);

    sel->start.s.line = NULL;
    sel->end.s.line = NULL;

    sel->state = state_sel_none;

    for (size_t i = 1; i < sel->seg_size; i++) {
        sel->seg[i]->line->selection_index = SELECTION_EMPTY;
        free(sel->seg[i]);
    }

    sel->seg_size = 1;

    if (sel->targ != clip_invalid && !sel->keep_selection) {
        window_set_clip(sel->win, NULL, sel->targ);
        sel->targ = clip_invalid;
    }
}

bool selection_intersects(struct selection_state *sel, struct line *line, int16_t x0, int16_t x1) {
    struct segments *head = seg_head(sel, line);
    if (!head) return 0;

    foreach_segment_indexed(seg, idx, head)
        if (idx <= x1 - 1 && idx + seg->length - 1 >= x0)
            return 1;
    return 0;
}

static void damage_head(struct segments *head) {
    struct cell *cell = head->line->cell;
    foreach_segment_indexed(seg, idx, head) {
        if (head->line->size < idx + seg->length) {
            head->line->force_damage = true;
            return;
        }

        for (ssize_t i = idx; i < seg->length + idx; i++)
            cell[i].drawn = false;
    }
}

void selection_damage(struct selection_state *sel, struct line *line) {
    struct segments *head = seg_head(sel, line);
    if (head) damage_head(head);
}

static struct line_span snap_backward(struct selection_state *sel, struct line_span pos, enum snap snap) {
    const struct separator_table *seps = &sel->screen->seps;

    assert(pos.line);

    if (snap == snap_all) {
        pos.offset = 0;
        struct line *prev_line;
        for (;;) {
            prev_line = pos.line->prev;
            if (!prev_line) break;
            pos.line = prev_line;
        }
    } else if (snap == snap_command) {
        pos.offset = 0;
        struct line *prev_line;
        for (;;) {
            prev_line = pos.line->prev;
            if (!prev_line ||
                prev_line->sh_cmd_start ||
                pos.line->sh_ps1_start) break;
            pos.line = prev_line;
        }
    } else if (snap == snap_line) {
        pos.offset = 0;
        struct line *prev_line;
        for (;;) {
            prev_line = pos.line->prev;
            if (!prev_line || !prev_line->wrapped) break;
            pos.line = prev_line;
        }
    } else if (snap == snap_word) {
        struct line *line = pos.line, *prev;
        if (pos.offset >= line->size) {
            pos.offset = line->size;
            return pos;
        }

        for (;;) {
            /* We should not land on the second cell of a wide character */
            pos.offset -= !line->cell[pos.offset].ch && pos.offset && cell_wide(line->cell + pos.offset - 1);

            bool sep_cur = is_separator(cell_get(line->cell + pos.offset), seps);

            /* Go backwards until we hit word border */

            for (; pos.offset; ) {
                int delta = 1 + (pos.offset > 1 && cell_wide(line->cell + pos.offset - 2));
                if (pos.offset - delta < 0) break;
                if (sep_cur != is_separator(cell_get(line->cell + pos.offset - delta), seps)) goto out;
                pos.offset -= delta;
            }

            /* Go to previous line only if:
             *     - it exists
             *     - it is wrapped
             *     - it ends with character of same class */

            if (!(prev = pos.line->prev) || !prev->wrapped) break;
            if (!prev->size) break;

            line = prev;

            int delta = 1 + (line->size > 1 && cell_wide(line->cell + line->size - 2));
            if (is_separator(cell_get(line->cell + line->size - delta), seps) != sep_cur) break;

            pos.line = prev;
            pos.offset = line->size - delta;
        }
    }

out:
    pos.offset -= pos.offset && !pos.line->cell[pos.offset].ch && cell_wide(pos.line->cell + pos.offset - 1);

    return pos;
}

static struct line_span snap_forward(struct selection_state *sel, struct line_span pos, enum snap snap) {
    const struct separator_table *seps = &sel->screen->seps;

    if (snap == snap_all) {
        struct line *next = pos.line, *line, *nonemptyline = pos.line;
        do {
            line = next;
            next = line->next;
            if (line->size)
                nonemptyline = line;
        } while (next);
        pos.line = nonemptyline;
        pos.offset = SNAP_RIGHT;
    } else if (snap == snap_command) {
        struct line *next = pos.line, *line;
        do line = next, next = line->next;
        while (next &&
               !next->sh_ps1_start &&
               !line->sh_cmd_start);
        pos.line = line;
        pos.offset = SNAP_RIGHT;
    } else if (snap == snap_line) {
        struct line *next = pos.line, *line;
        do line = next, next = line->next;
        while (next && line->wrapped);
        pos.line = line;
        pos.offset = SNAP_RIGHT;
    } else if (snap == snap_word) {
        struct line *line = pos.line, *next;
        if (pos.offset >= line->size) {
            pos.offset = SNAP_RIGHT;
            return pos;
        }

        for (;;) {
            /* We should not land on the second cell of a wide character */
            pos.offset -= !line->cell[pos.offset].ch && pos.offset && cell_wide(line->cell + pos.offset - 1);
            bool sep_cur = is_separator(cell_get(line->cell + pos.offset), seps);

            /* Go forward until we hit word border */
            for (; pos.offset < line->size; ) {
                int delta = 1 + (cell_wide(line->cell + pos.offset) && pos.offset < line->size - 1);
                if (line->size <= pos.offset + delta) break;
                if (sep_cur != is_separator(cell_get(line->cell + pos.offset + delta), seps)) goto out;
                pos.offset += delta;
            }

            /* Go to previous line only if:
             *     - it exists
             *     - it is wrapped
             *     - it ends with character of same class */

            if (!line->wrapped || !(next = pos.line->next)) break;

            line = next;

            if (!line->size) break;
            if (is_separator(cell_get(line->cell), seps) != sep_cur) break;

            pos.line = next;
            pos.offset = 0;
        }
    }

out:
    /* We should not land on the first cell of a wide character */
    if (pos.line && pos.offset + 1 < pos.line->size)
        pos.offset += cell_wide(pos.line->cell + pos.offset);

    return pos;
}

/*
 * This function converts an absolute position
 * represented as pos into virtual position of the visual line
 * on screen return back to pos and offset in that line
 * as a return value of the function.
 */

static inline ssize_t virtual_pos(struct screen *scr, struct line_span *pos) {
    struct line_span orig = *pos, next = *pos;
    next.offset = 0;

    do {
        *pos = next;
        if (screen_span_shift(scr, &next)) break;
    } while (line_span_cmp(&orig, &next) >= 0);

    return orig.offset - pos->offset;
}

static inline struct line_span absolute_pos(struct screen *scr, ssize_t x, ssize_t y) {
    struct line_span offset = screen_view(scr);
    screen_span_shift_n(scr, &offset, y);
    screen_span_width(scr, &offset);

    /* Clamp mouse selection for intermediate line
     * segments, which are shorter than screen width. */
    if (offset.width && x >= offset.width &&
            offset.offset + offset.width < offset.line->size)
        x = offset.width - 1;

    offset.offset += x;
    return offset;
}

static void damage_changed(struct selection_state *sel, struct segments **old, size_t old_size) {
    for (size_t i = 1; i < old_size; i++) {
        struct line *line = old[i]->line;
        struct segments *new_head = seg_head(sel, line);
        if (!new_head) {
            damage_head(old[i]);
        } else {
            struct segment *seg_new = new_head->segs, *seg_old = old[i]->segs;
            struct segment *seg_new_end = seg_new + new_head->size, *seg_old_end = seg_old + old[i]->size;
            ssize_t new_start = seg_new->offset, old_start = seg_old->offset;
            ssize_t new_end = new_start + seg_new->length, old_end = old_start + seg_old->length;

            new_head->new_line_flag = 0;

            for (; new_end != INTPTR_MAX || old_end != INTPTR_MAX;) {
                bool advance_new = 0, advance_old = 0;
                ssize_t from = 0, to = 0;

                if (new_start < old_start) {
                    from = new_start;
                    to = MIN(new_end, old_start);
                } else if (new_start > old_start) {
                    from = old_start;
                    to = MIN(old_end, new_start);
                }

                if (old_end <= new_end) {
                    new_start = old_end;
                    advance_old = 1;
                }

                if (old_end >= new_end) {
                    old_start = new_end;
                    advance_new = 1;
                }

                if (to <= line->size) {
                    while (from < to)
                        line->cell[from++].drawn = 0;
                } else line->force_damage = 1;

                if (advance_old) {
                    if (seg_old + 1 < seg_old_end) {
                        seg_old++;
                        old_start = old_end + seg_old->offset;
                        old_end = old_start + seg_old->length;
                    } else {
                        old_end = old_start = INTPTR_MAX;
                    }
                }
                if (advance_new) {
                    if (seg_new + 1 < seg_new_end) {
                        seg_new++;
                        new_start = new_end + seg_new->offset;
                        new_end = new_start + seg_new->length;
                    } else {
                        new_end = new_start = INTPTR_MAX;
                    }
                }
            }
        }
        free(old[i]);
    }

    free(old);

    for (size_t i = 1; i < sel->seg_size; i++)
        if (sel->seg[i]->new_line_flag)
            damage_head(sel->seg[i]);
}

static void decompose(struct selection_state *sel, struct screen *scr, struct line_span start, struct line_span end) {
    if (sel->rectangular) {
        struct line_span vstart = start, vend = end;
        ssize_t vstart_x = virtual_pos(scr, &vstart);
        ssize_t vend_x = virtual_pos(scr, &vend);
        if (vstart_x > vend_x)
            SWAP(vstart_x, vend_x);

        do {
            append_segment(sel, vstart.line, vstart.offset + vstart_x, vstart.offset + vend_x + 1);
            if (screen_span_shift(scr, &vstart)) break;
        } while (line_span_cmp(&vstart, &vend) <= 0);

    } else {
        for (; start.line->seq < end.line->seq; start.line = start.line->next) {
            append_segment(sel, start.line, start.offset, SNAP_RIGHT);
            start.offset = 0;
        }
        append_segment(sel, end.line, start.offset, end.offset + 1);
    }
}

void init_selection(struct selection_state *sel, struct window *win, struct screen *scr) {
    sel->seg_caps = 4;
    sel->win = win;
    sel->screen = scr;
    sel->seg_size = 1;
    sel->seg = xzalloc(sel->seg_caps * sizeof *sel->seg);
}

void free_selection(struct selection_state *sel) {
    for (size_t i = 1; i < sel->seg_size; i++) {
        sel->seg[i]->line->selection_index = SELECTION_EMPTY;
        free(sel->seg[i]);
    }

    poller_unset(&sel->scroll_timer);

    free(sel->seg);
    sel->seg_caps = 0;
    sel->seg_size = 0;
    sel->seg = NULL;
}

void selection_scrolled(struct selection_state *sel, struct screen *scr, ssize_t top, ssize_t bottom, bool save) {
    if (!sel->start.s.line || !sel->end.s.line) goto clear;

    if (!save) {
        struct line_span top_pos = screen_span(scr, top);
        struct line_span bottom_pos = screen_span(scr, bottom - 1);

        if ((line_span_cmp(&sel->start.s, &top_pos) >= 0 &&
             line_span_cmp(&sel->start.s, &bottom_pos) <= 0) !=
            (line_span_cmp(&sel->end.s, &top_pos) >= 0 &&
             line_span_cmp(&sel->end.s, &bottom_pos) <= 0)) goto clear;
    } else {
        struct line_span bottom_pos = screen_span(scr, bottom - 1);

        if ((line_span_cmp(&sel->start.s, &bottom_pos) <= 0) !=
            (line_span_cmp(&sel->end.s, &bottom_pos) <= 0)) goto clear;
    }

    selection_view_scrolled(sel, scr);
    return;

clear:
    selection_clear(sel, false);
}

static struct segments **clone_segments(struct segments **prev_heads, size_t prev_size) {
    struct segments **tmp = xalloc(sizeof *prev_heads * prev_size);
    /* First segment is always NULL */
    tmp[0] = NULL;
    for (size_t i = 1; i < prev_size; i++) {
        struct segments *segs = prev_heads[i];
        assert(segs);
        size_t sz = sizeof segs->segs[0] * segs->caps + sizeof *segs;
        tmp[i] = xalloc(sz);
        memcpy(tmp[i], segs, sz);
    }
    return tmp;
}

static void apply_selection_change(struct selection_state *sel, struct screen *scr, bool keep_old) {
    struct line_span nstart = sel->start.s;
    struct line_span nend = sel->end.s;
    enum snap sstart = sel->snap_start, send = sel->snap_end;

    if (line_span_cmp(&nstart, &nend) > 0) {
        SWAP(nstart, nend);
        SWAP(sstart, send);
    }

    nstart = snap_backward(sel, nstart, sstart);
    nend = snap_forward(sel, nend, send);

    struct segments **prev_heads = sel->seg;
    size_t prev_size = sel->seg_size;

    if (!keep_old) {
        for (size_t i = 1; i < prev_size; i++)
            prev_heads[i]->line->selection_index = 0;
        init_selection(sel, sel->win, scr);
    } else {
        /* If we keep previous selection we have to copy
         * previous ones for the damage calculation. */
        prev_heads = clone_segments(prev_heads, prev_size);
    }

    if (sel->state == state_sel_progress || sel->state == state_sel_released)
        decompose(sel, scr, nstart, nend);

    /* Make changed cells dirty */
    damage_changed(sel, prev_heads, prev_size);
}

static void selection_changed(struct selection_state *sel, struct screen *scr, uint8_t state, uint32_t modifiers) {
    bool rectangular = modifiers & mask_mod_1;
    struct instance_config *cfg = window_cfg(sel->win);
    struct line_span pos = absolute_pos(scr, sel->pointer_x, sel->pointer_y);
    assert(pos.line);

    if (state == state_sel_pressed) {
        struct timespec now;
        clock_gettime(CLOCK_TYPE, &now);

        if (ts_diff(&sel->click1, &now) < cfg->triple_click_time)
            sel->snap_end = rectangular ? snap_command : snap_line;
        else if (ts_diff(&sel->click0, &now) < cfg->double_click_time)
            sel->snap_end = snap_word;
        else
            sel->snap_end = snap_none;

        sel->click1 = sel->click0;
        sel->click0 = now;

        /* Keep the first anchor unchanged if shift is held */
        if ((modifiers & mask_shift) && sel->start.s.line) {
            state = state_sel_progress;
        } else {
            replace_handle(&sel->start, &pos);
            sel->snap_start = sel->snap_end;
        }

    } else if (!sel->start.s.line) {
        /* If top line has been reset due to
         * the limited size of scrollback, we
         * have to reset it to the current top
         * line of the buffer */
        struct line_span top = screen_top(scr);
        replace_handle(&sel->start, &top);
    }

    /* If we have not moved a mouse but have double/tripple clicked,
     * change the state of selection to state_sel_progress anyways,
     * since we have selected something. Also make selection progress
     * if we will keep the old selection with Ctrl+Click */
    sel->state = state == state_sel_pressed && (sel->snap_start != snap_none ||
                 ((sel->state != state_sel_none && sel->state != state_sel_pressed) && modifiers & mask_control)) ? state_sel_progress : state;
    sel->rectangular = rectangular;
    replace_handle(&sel->end, &pos);

    apply_selection_change(sel, scr, modifiers & mask_control);
}

struct mouse_selection_iterator selection_begin_iteration(struct selection_state *sel, struct line_span *view) {
    struct segments *head = seg_head(sel, view->line);
    struct mouse_selection_iterator it = { 0 };
    if (!head || !head->size) return it;

    foreach_segment_indexed(seg, idx, head);

    it.seg = head->segs + head->size - 1;
    it.idx = idx;
    return it;
}

bool is_selected_prev(struct mouse_selection_iterator *it, struct line_span *view, int16_t x0) {
    if (!it->idx) return 0;

    ssize_t x = x0 + view->offset;

    do {
        assert(it->idx >= 0);

        if (x >= it->idx) return 0;
        if (x >= it->idx - it->seg->length) return 1;

        it->idx -= it->seg->length + it->seg->offset;
        it->seg--;
    } while (it->idx && x < it->idx);

    return 0;
}

static void append_line(size_t *pos, size_t *cap, uint8_t **res, struct line *line, ssize_t x0, ssize_t x1) {
    ssize_t max_x = MIN(x1, line_length(line));

    if (*pos) {
        adjust_buffer((void **)res, cap, *pos + 2, 1);
        (*res)[(*pos)++] = '\n';
    }

    for (ssize_t j = x0; j < max_x; j++) {
        uint8_t buf[UTF8_MAX_LEN];
        if (line->cell[j].ch) {
            size_t len = utf8_encode(cell_get(&line->cell[j]), buf, buf + UTF8_MAX_LEN);
            /* 2 is space for '\n' and '\0' */
            adjust_buffer((void **)res, cap, *pos + len + 2, 1);
            memcpy(*res + *pos, buf, len);
            *pos += len;
        }
    }
}

static uint8_t *selection_data(struct selection_state *sel) {
    if (sel->state == state_sel_released) {
        uint8_t *res = xalloc(SEL_INIT_SIZE * sizeof(*res));
        size_t pos = 0, cap = SEL_INIT_SIZE;

        for (size_t i = 1; i < sel->seg_size; i++) {
            struct segments *head = sel->seg[i];
            foreach_segment_indexed(seg, idx, head)
                append_line(&pos, &cap, &res, head->line, idx, idx + seg->length);
        }

        res[pos] = '\0';
        return res;
    } else return NULL;
}

void selection_select_all(struct selection_state *sel, struct screen *scr) {
    struct line_span start = screen_view(scr);
    replace_handle(&sel->start, &start);
    replace_handle(&sel->end, &start);
    sel->snap_end = snap_all;
    sel->snap_start = snap_all;
    sel->rectangular = false;
    sel->state = state_sel_released;
    apply_selection_change(sel, scr, false);

    sel->targ = sel->select_to_clipboard ? clip_clipboard : clip_primary;
    window_set_clip(sel->win, selection_data(sel), sel->targ);
}

void selection_view_scrolled(struct selection_state *sel, struct screen *scr) {
    if (sel->state == state_sel_progress || sel->state == state_sel_pressed)
        selection_changed(sel, scr, state_sel_progress, sel->rectangular*mask_mod_1);
}

static inline void adj_coords(struct window *win, int16_t *x, int16_t *y, bool pixel) {
    struct extent c = window_get_cell_size(win);
    struct border b = window_get_border(win);
    struct extent g = window_get_grid_size(win);

    *x = MAX(0, MIN(g.width - 1, (*x - b.left)));
    *y = MAX(0, MIN(g.height - 1, (*y - b.top)));

    if (!pixel) {
         *x /= c.width;
         *y /= c.height;
    }
}

static bool handle_pending_scroll(void *sel_) {
    struct selection_state *sel = sel_;
    if (!sel->pending_scroll || sel->state != state_sel_progress)
        return false;

    screen_scroll_view(sel->screen, sel->pending_scroll);
    window_reset_delayed_redraw(sel->win);
    return true;
}

void selection_load_config(struct selection_state *sel) {
    poller_unset(&sel->scroll_timer);
}

static void update_pending_scroll(struct selection_state *sel, struct screen *scr, int16_t y) {
    struct extent c = window_get_cell_size(sel->win);
    struct border b = window_get_border(sel->win);
    struct extent g = window_get_grid_size(sel->win);

    if (y - b.top>= g.height) sel->pending_scroll = MIN(-1, (g.height + b.top - y - c.height + 1) / c.height / 2);
    else if (y < b.top) sel->pending_scroll = MAX(1, (b.top - y + c.height - 1) / c.height / 2);

    if (!sel->scroll_timer && sel->pending_scroll) {
        sel->pending_scroll *= CHAR_BIT*sizeof(sel->pending_scroll) - __builtin_clz(abs(sel->pending_scroll));

        struct instance_config *cfg = window_cfg(sel->win);
        poller_set_timer(&sel->scroll_timer, handle_pending_scroll, sel, cfg->select_scroll_time);
        screen_scroll_view(scr, sel->pending_scroll);
        window_reset_delayed_redraw(sel->win);
    } else if (sel->scroll_timer && !sel->pending_scroll) {
        poller_unset(&sel->scroll_timer);
    }
}

void mouse_report_locator(struct term *term, uint8_t evt, int16_t x, int16_t y, uint32_t mask) {
    uint32_t lmask = 0;
    if (mask & mask_button_3) lmask |= 1;
    if (mask & mask_button_2) lmask |= 2;
    if (mask & mask_button_1) lmask |= 4;
    if (mask & mask_button_4) lmask |= 8;

    struct window *win = term_window(term);
    struct border b = window_get_border(win);
    struct extent g = window_get_grid_size(win);

    if (x < b.left || x >= g.width + b.left || y < b.top || y > g.height + b.top) {
        if (evt == 1) term_answerback(term, CSI"0&w");
    } else {
        adj_coords(win, &x, &y, term_get_mstate(term)->locator_pixels);
        term_answerback(term, CSI"%d;%d;%d;%d;1&w", evt, lmask, y + 1, x + 1);
    }
}

void mouse_set_filter(struct term *term, iparam_t xs, iparam_t xe, iparam_t ys, iparam_t ye) {
    if (xs > xe) SWAP(xs, xe);
    if (ys > ye) SWAP(ys, ye);

    struct mouse_state *loc = term_get_mstate(term);
    struct window *win = term_window(term);

    if (loc->locator_pixels) {
        struct extent g = window_get_grid_size(win);
        xs = MAX(0, MIN(xs, (iparam_t)g.width));
        xe = MAX(0, MIN(xe, (iparam_t)g.width - 1)) + 1;
        ys = MAX(0, MIN(ys, (iparam_t)g.height));
        ye = MAX(0, MIN(ye, (iparam_t)g.height - 1)) + 1;
    } else {
        struct screen *scr = term_screen(term);
        iparam_t w = screen_width(scr);
        iparam_t h = screen_height(scr);

        xs = MAX(0, MIN(xs, w));
        xe = MAX(0, MIN(xe, w - 1)) + 1;
        ys = MAX(0, MIN(ys, h));
        ye = MAX(0, MIN(ye, h - 1)) + 1;

        struct extent c = window_get_cell_size(win);
        struct border b = window_get_border(win);
        xs = xs * c.width + b.left;
        xe = xe * c.width + b.left;
        ys = ys * c.height + b.top;
        ye = ye * c.height + b.top;
    }

    loc->filter = (struct rect) { xs, ys, xe - xs, ye - ys };
    loc->locator_filter = 1;

    window_set_mouse(term_window(term), true);
}

#if USE_URI
static inline bool is_button1_down(struct mouse_event *ev, uint32_t uri_mask) {
    return (ev->mask & mask_mod_mask) == uri_mask &&
           ((ev->event == mouse_event_press && ev->button == 0) ||
            (ev->mask & mask_button_1 && (ev->event != mouse_event_release || ev->button != 0)));
}

static void update_active_uri(struct screen *scr, struct window *win, struct mouse_event *ev) {
    if (window_cfg(win)->uri_mode == uri_mode_off) return;

    struct extent c = window_get_cell_size(win);
    struct border b = window_get_border(win);
    struct extent g = window_get_grid_size(win);

    uint32_t uri = EMPTY_URI;
    if ((ev->x >= b.left && ev->x < g.width + b.left) && (ev->y >= b.top && ev->y < g.height + b.top)) {
        int16_t x = (ev->x - b.left) / c.width;
        int16_t y = (ev->y - b.top) / c.height;

        struct line_span pos = screen_view(scr);
        screen_span_shift_n(scr, &pos, y);
        screen_span_width(scr, &pos);

        if (x < pos.width && pos.offset + x < pos.line->size)
            uri = attr_at(pos.line, pos.offset + x)->uri;
    }

    uint32_t uri_mask = window_cfg(win)->uri_click_mask;
    window_set_active_uri(win, uri, is_button1_down(ev, uri_mask));

    if (uri && ev->event == mouse_event_release && ev->button == 0 &&
            (ev->mask & mask_mod_mask) == (uri_mask & mask_mod_mask))
        uri_open(window_cfg(win)->open_command, uri);
}
#else
static void update_active_uri(struct screen *scr, struct window *win, struct mouse_event *ev) {
    (void)scr, (void)win, (void)ev;
}
#endif

static int report_locator_event(struct term *term, struct mouse_event ev, struct mouse_state *loc) {
    if (loc->locator_filter) {
        if (ev.x < loc->filter.x || ev.x >= loc->filter.x + loc->filter.width ||
                ev.y < loc->filter.y || ev.y >= loc->filter.y + loc->filter.height) {
            if (ev.event == mouse_event_press) ev.mask |= 1 << (ev.button + 8);
            mouse_report_locator(term, 10, ev.x, ev.y, ev.mask);
            loc->locator_filter = 0;
            window_set_mouse(term_window(term), loc->mouse_mode == mouse_mode_motion || USE_URI);
            return 1;
        }
    }

    if (loc->locator_enabled) {
        if (ev.event == mouse_event_motion) return 0;
        if (ev.event == mouse_event_press && !loc->locator_report_press) return 0;
        if (ev.event == mouse_event_release && !loc->locator_report_release) return 0;

        if (ev.button < 3) {
            if (loc->locator_oneshot) {
                loc->locator_enabled = 0;
                loc->locator_oneshot = 0;
            }

            if (ev.event == mouse_event_press) ev.mask |= 1 << (ev.button + 8);
            mouse_report_locator(term, 2 + ev.button * 2 + (ev.event == mouse_event_release), ev.x, ev.y, ev.mask);
            return 1;
        }
    }

    return 0;
}

int report_mouse_event(struct term *term, struct mouse_event ev) {
    struct mouse_state *loc = term_get_mstate(term);

    if (loc->locator_enabled | loc->locator_filter)
        return report_locator_event(term, ev, loc);

    if (loc->mouse_mode == mouse_mode_none)
        return 0;

    int reported = 1;
    enum mouse_mode md = loc->mouse_mode;

    if (md == mouse_mode_x10 && ev.button > 2) return 0;

    adj_coords(term_window(term), &ev.x, &ev.y, loc->mouse_format == mouse_format_pixel);

    if (ev.event == mouse_event_motion) {
        if (md != mouse_mode_motion && md != mouse_mode_drag) return 0;
        if (!(ev.mask & ~mask_mod_mask_full)) {
            if (md == mouse_mode_drag) return 0;
            ev.button = 32 + 3;
        } else {
            ev.button = 32 + loc->reported_button;
        }

        /* We should not consume this suppressed event by mouse selection */
        if (ev.x == loc->reported_x && ev.y == loc->reported_y) return 2;

        reported = 2;
    } else {
        if (ev.button > 6) ev.button += 128 - 7;
        else if (ev.button > 2) ev.button += 64 - 3;

        if (ev.event == mouse_event_release) {
            if (md == mouse_mode_x10) return 0;
            /* Don't report wheel release events */
            if (ev.button == 64 || ev.button == 65) return 0;
            /* 3 is `release` for every mode except SGR */
            if (loc->mouse_format != mouse_format_sgr) ev.button = 3;
        } else {
            loc->reported_button = ev.button;
        }
    }

    if (md != mouse_mode_x10) {
        if (ev.mask & mask_shift) ev.button |= 4;
        if (ev.mask & mask_mod_1) ev.button |= 8;
        if (ev.mask & mask_control) ev.button |= 16;
    }

    switch (loc->mouse_format) {
    case mouse_format_sgr:
    case mouse_format_pixel:
        term_answerback(term, CSI"<%"PRIu8";%"PRIu16";%"PRIu16"%c",
                ev.button, ev.x + 1, ev.y + 1, ev.event == mouse_event_release ? 'm' : 'M');
        break;
    case mouse_format_utf8:;
        size_t off = 0;
        uint8_t buf[UTF8_MAX_LEN * 3 + 3];
        off += utf8_encode(ev.button + ' ', buf + off, buf + sizeof buf);
        off += utf8_encode(ev.x + 1 + ' ', buf + off, buf + sizeof buf);
        utf8_encode(ev.y + 1 + ' ', buf + off, buf + sizeof buf);
        term_answerback(term, CSI"%s%s",
                term_get_kstate(term)->keyboard_mapping == keymap_sco ? ">M" : "M", buf);
        break;
    case mouse_format_uxvt:
        term_answerback(term, CSI"%"PRIu8";%"PRIu16";%"PRIu16"M", ev.button + ' ', ev.x + 1, ev.y + 1);
        break;
    case mouse_format_default:
        if (ev.x > 222 || ev.y > 222) return reported;
        term_answerback(term, CSI"%s%c%c%c",
                term_get_kstate(term)->keyboard_mapping == keymap_sco ? ">M" : "M",
                ev.button + ' ', ev.x + 1 + ' ', ev.y + 1 + ' ');
    }

    loc->reported_x = ev.x;
    loc->reported_y = ev.y;
    return reported;
}

#define THRESHOLD (3*3)

static inline bool significantly_moved(struct selection_state *sel, struct mouse_event *ev) {
    return (sel->pointer_x_raw - ev->x)*(sel->pointer_x_raw - ev->x) +
           (sel->pointer_y_raw - ev->y)*(sel->pointer_y_raw - ev->y) > THRESHOLD;
}

static void update_selection(struct screen *scr, struct selection_state *sel, struct mouse_event ev) {
    adj_coords(sel->win, &ev.x, &ev.y, 0);
    sel->pointer_x = ev.x;
    sel->pointer_y = ev.y;
    selection_changed(sel, scr, ev.event + 1, ev.mask);
}

void mouse_handle_input(struct term *term, struct mouse_event ev) {
    struct mouse_state *loc = term_get_mstate(term);
    struct selection_state *sel = term_get_sstate(term);
    struct screen *scr = term_screen(term);
    sel->pending_scroll = 0;

    uint32_t force_mouse_mask = window_cfg(term_window(term))->force_mouse_mask;
    bool force_mouse_by_mod = force_mouse_mask != UINT32_MAX && (ev.mask & force_mouse_mask) == force_mouse_mask;
    bool force_mouse = force_mouse_by_mod || loc->force_mouse || term_get_kstate(term)->keyboard_vt52 || sel->state == state_sel_progress;
    bool override_active = force_mouse_by_mod && ((loc->locator_enabled | loc->locator_filter) || loc->mouse_mode != mouse_mode_none) &&
            !term_get_kstate(term)->keyboard_vt52;

    int reported = 0;
    if (!force_mouse)
        reported = report_mouse_event(term, ev);

    if (ev.event == mouse_event_release && !reported) {
        /* Scroll view */
        if (ev.button == 3 || ev.button == 4) {
            ssize_t direction = 2 *(ev.button == 3) - 1;
            if (ev.mask & mask_mod_1) {
                term_scroll_view_to_cmd(term, direction);
            } else {
                int16_t amount;
                if (ev.mask & mask_shift) {
                    amount = window_cfg(sel->win)->page_amount;
                    if (amount == -1)
                        amount = screen_height(term_screen(term));
                } else {
                    amount = window_cfg(sel->win)->scroll_amount;
                }
                term_scroll_view(term, direction * amount);
            }
            return;
        }

        /* Paste */
        if (ev.button == 1) {
            window_paste_clip(term_window(term), clip_primary);
            return;
        }
    }

    if (!override_active || force_mouse_mask == UINT32_MAX)
        force_mouse_mask = 0;
    if (reported == 2 || (reported == 1 && (loc->mouse_mode == mouse_mode_drag ||
                                            loc->mouse_mode == mouse_mode_motion)))
        return;

    switch (ev.event) {
    case mouse_event_press:
        if (ev.button == 0) {
            update_active_uri(scr, sel->win, &ev);

            sel->pointer_x_raw = ev.x;
            sel->pointer_y_raw = ev.y;

            ev.mask &= ~force_mouse_mask;
            update_selection(scr, sel, ev);
        }
        break;
    case mouse_event_release:
        if (ev.button == 0) {
            if (sel->state == state_sel_progress) {
                window_set_active_uri(term_window(term), EMPTY_URI, 0);

                ev.mask &= ~force_mouse_mask;
                update_selection(scr, sel, ev);

                sel->targ = sel->select_to_clipboard ? clip_clipboard : clip_primary;
                window_set_clip(sel->win, selection_data(sel), sel->targ);
            } else {
                update_active_uri(scr, sel->win, &ev);
                selection_clear(sel, true);
            }
        }
        break;
    case mouse_event_motion:
        if ((ev.mask & mask_button_1) && (sel->state == state_sel_progress ||
                                          (sel->state == state_sel_pressed && significantly_moved(sel, &ev)))) {
            window_set_active_uri(term_window(term), EMPTY_URI, 0);

            ev.mask &= ~force_mouse_mask;
            update_selection(scr, sel, ev);
            update_pending_scroll(sel, scr, ev.y);
        } else {
            update_active_uri(scr, sel->win, &ev);
        }
        break;
    }
}
