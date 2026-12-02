#ifndef COMMENTS_SECTION_HPP
#define COMMENTS_SECTION_HPP

#include <string_view>

namespace txthighlight::assets {

// Shared comment list UI, embedded underneath the text, raster image, or
// directory listing and above the REST API reference on each page.
//
// `comments_section` contains "<!-- COMMENTS_PATH_SOURCE -->", replaced at
// render time with "query" (for /annotate?path=...) or "pathname" (for
// directory listing routes).

inline constexpr std::string_view comments_style = R"TXTCSS(
.comments-outer {
  max-width: 68ch;
  margin: 0 auto 1.25rem;
  padding: 0 max(1rem, env(safe-area-inset-left)) 0
    max(1rem, env(safe-area-inset-right));
}

.comments-section {
  padding: clamp(0.875rem, 2vw, 1.25rem);
  border: 1px solid var(--border, #d5d5dc);
  border-radius: var(--radius, 0.625rem);
  background: #fff;
  color: #17171a;
}

.comments-section .comments-header {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: 0.5rem;
  margin-bottom: 0.75rem;
}

.comments-section h2 {
  margin: 0;
  font-size: 1.15rem;
  font-weight: 650;
}

.comments-section .comments-count {
  color: var(--muted, #6b6b74);
  font-size: 0.875rem;
  font-weight: 500;
}

.comments-section .comments-empty {
  margin: 0 0 0.875rem;
  color: var(--muted, #6b6b74);
  font-size: 0.9375rem;
}

.comments-section .comments-list {
  list-style: none;
  margin: 0 0 1rem;
  padding: 0;
  display: flex;
  flex-direction: column;
  gap: 0.625rem;
}

.comments-section .comment-item {
  padding: 0.75rem;
  border: 1px solid var(--border, #d5d5dc);
  border-radius: var(--radius, 0.625rem);
  background: var(--surface, #f5f5f8);
}

.comments-section .comment-text {
  margin: 0;
  font-size: 0.9375rem;
  line-height: 1.55;
  white-space: pre-wrap;
  overflow-wrap: anywhere;
}

.comments-section .comment-footer {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: 0.5rem;
  margin-top: 0.625rem;
}

.comments-section .comment-meta {
  color: var(--muted, #6b6b74);
  font-size: 0.8125rem;
}

.comments-section .comment-actions,
.comments-section .comment-edit-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 0.5rem;
}

.comments-section .comment-edit-actions {
  justify-content: flex-end;
  margin-top: 0.625rem;
}

.comments-section textarea {
  width: 100%;
  min-height: 5.5rem;
  padding: 0.625rem 0.75rem;
  border: 1px solid var(--border, #d5d5dc);
  border-radius: var(--radius, 0.625rem);
  background: #fff;
  color: inherit;
  font: inherit;
  font-size: 1rem; /* 16px keeps iOS from zooming on focus */
  line-height: 1.5;
  resize: vertical;
}

.comments-section button {
  min-height: 2.25rem;
  padding: 0 0.875rem;
  border: 1px solid var(--border, #d5d5dc);
  border-radius: var(--radius, 0.625rem);
  background: #fff;
  color: inherit;
  font: inherit;
  font-size: 0.875rem;
  font-weight: 500;
  cursor: pointer;
  touch-action: manipulation;
}

.comments-section button:hover:not(:disabled) {
  background: #eaeaef;
}

.comments-section button.primary {
  background: var(--accent, #0a6cff);
  border-color: var(--accent, #0a6cff);
  color: #fff;
  font-weight: 600;
}

.comments-section button.primary:hover:not(:disabled) {
  background: #0857cc;
}

.comments-section button:disabled {
  background: #f4f4f7;
  border-color: #e2e2e8;
  color: #85858f;
  cursor: default;
}

.comments-section :is(button, textarea):focus-visible {
  outline: 2px solid var(--accent, #0a6cff);
  outline-offset: 2px;
}

.comments-section .comment-compose {
  display: flex;
  flex-direction: column;
  gap: 0.5rem;
}

.comments-section .comment-compose-label {
  font-size: 0.875rem;
  font-weight: 600;
}

.comments-section .comment-compose-actions {
  display: flex;
  justify-content: flex-end;
}

.comments-section .comment-compose-actions button {
  min-height: 2.5rem;
  padding: 0 1rem;
}

@media (max-width: 40rem) {
  .comments-section button {
    min-height: 2.75rem;
  }

  .comments-section .comment-compose-actions button {
    width: 100%;
    min-height: 2.75rem;
  }
}
)TXTCSS";

inline constexpr std::string_view comments_section =
    R"TXTHTML(<section id="commentsSection" class="comments-section" data-path-source="<!-- COMMENTS_PATH_SOURCE -->" aria-labelledby="commentsHeading">
  <div class="comments-header">
    <h2 id="commentsHeading">Comments</h2>
    <span id="commentsCount" class="comments-count"></span>
  </div>
  <p id="commentsEmpty" class="comments-empty">Loading comments…</p>
  <ul id="commentsList" class="comments-list" hidden></ul>
  <form id="commentComposeForm" class="comment-compose">
    <label class="comment-compose-label" for="newCommentText">Add a comment</label>
    <textarea id="newCommentText" placeholder="Write a comment…"></textarea>
    <div class="comment-compose-actions">
      <button type="submit" id="addCommentBtn" class="primary" disabled>Add comment</button>
    </div>
  </form>
</section>)TXTHTML";

inline constexpr std::string_view comments_script = R"TXTHTML(<script>
  (() => {
    function createEnum(name, members) {
      const enumeration = {};
      for (const member of members) {
        enumeration[member] = member;
      }
      Object.defineProperty(enumeration, 'name', { value: name });
      return Object.freeze(enumeration);
    }

    function assertEnum(enumeration, value) {
      if (!Object.values(enumeration).includes(value)) {
        throw new RangeError(`${enumeration.name}: unknown value ${JSON.stringify(value)}`);
      }
      return value;
    }

    const CommentAction = createEnum('CommentAction', ['add', 'update', 'remove_id']);

    const CommentEvent = createEnum('CommentEvent', [
      'loaded',
      'load_failed',
      'updated',
      'edit_started',
      'edit_cancelled',
      'busy_changed',
    ]);

    const sectionEl = document.getElementById('commentsSection');
    if (!sectionEl) {
      return;
    }

    const countEl = document.getElementById('commentsCount');
    const emptyEl = document.getElementById('commentsEmpty');
    const listEl = document.getElementById('commentsList');
    const composeFormEl = document.getElementById('commentComposeForm');
    const newCommentTextEl = document.getElementById('newCommentText');
    const addCommentBtnEl = document.getElementById('addCommentBtn');

    const pathSource = sectionEl.dataset.pathSource;
    const targetPath =
      pathSource === 'query'
        ? new URLSearchParams(window.location.search).get('path') || '/'
        : window.location.pathname || '/';
    const commentsApiPath = `/api/comments?path=${encodeURIComponent(targetPath)}`;

    const state = {
      comments: [],
      loading: true,
      busy: false,
      editingId: null,
      editingDraft: '',
      loadError: '',
    };

    function escapeHtml(text) {
      return String(text)
        .replaceAll('&', '&amp;')
        .replaceAll('<', '&lt;')
        .replaceAll('>', '&gt;')
        .replaceAll('"', '&quot;')
        .replaceAll("'", '&#39;');
    }

    function formatTimestamp(isoString) {
      if (!isoString) {
        return '';
      }
      const date = new Date(isoString);
      if (Number.isNaN(date.getTime())) {
        return String(isoString);
      }
      return date.toLocaleString();
    }

    function formatMeta(comment) {
      const created = formatTimestamp(comment.created_at);
      if (comment.updated_at && comment.updated_at !== comment.created_at) {
        return `${created} · edited ${formatTimestamp(comment.updated_at)}`;
      }
      return created;
    }

    function syncComposeButton() {
      addCommentBtnEl.disabled = state.busy || state.loading || !newCommentTextEl.value.trim();
    }

    function renderComments() {
      const total = state.comments.length;
      countEl.textContent = state.loading ? '' : `${total} ${total === 1 ? 'comment' : 'comments'}`;

      if (state.loading) {
        emptyEl.textContent = 'Loading comments…';
        emptyEl.hidden = false;
        listEl.hidden = true;
      } else if (state.loadError && total === 0) {
        emptyEl.textContent = state.loadError;
        emptyEl.hidden = false;
        listEl.hidden = true;
      } else if (total === 0) {
        emptyEl.textContent = 'No comments yet.';
        emptyEl.hidden = false;
        listEl.hidden = true;
      } else {
        emptyEl.hidden = true;
        listEl.hidden = false;
      }

      const disabledAttr = state.busy ? ' disabled' : '';
      let html = '';
      for (const comment of state.comments) {
        const idAttr = escapeHtml(comment.id);
        if (comment.id === state.editingId) {
          const saveDisabled = state.busy || !state.editingDraft.trim() ? ' disabled' : '';
          html += `<li class="comment-item" data-comment-id="${idAttr}">
            <textarea class="comment-edit-input" data-edit-id="${idAttr}" aria-label="Edit comment"${disabledAttr}>${escapeHtml(state.editingDraft)}</textarea>
            <div class="comment-edit-actions">
              <button type="button" data-comment-action="cancel-edit"${disabledAttr}>Cancel</button>
              <button type="button" class="primary" data-comment-action="save-edit" data-id="${idAttr}"${saveDisabled}>Save</button>
            </div>
          </li>`;
        } else {
          html += `<li class="comment-item" data-comment-id="${idAttr}">
            <p class="comment-text">${escapeHtml(comment.text)}</p>
            <div class="comment-footer">
              <span class="comment-meta">${escapeHtml(formatMeta(comment))}</span>
              <div class="comment-actions">
                <button type="button" data-comment-action="start-edit" data-id="${idAttr}"${disabledAttr}>Modify</button>
                <button type="button" data-comment-action="delete" data-id="${idAttr}"${disabledAttr}>Delete</button>
              </div>
            </div>
          </li>`;
        }
      }
      listEl.innerHTML = html;
      newCommentTextEl.disabled = state.busy;
      syncComposeButton();
    }

    function transition(event, payload = {}) {
      assertEnum(CommentEvent, event);
      switch (event) {
        case CommentEvent.loaded:
          state.comments = payload.comments || [];
          state.loading = false;
          state.loadError = '';
          renderComments();
          return;

        case CommentEvent.load_failed:
          state.loading = false;
          state.loadError = payload.message || 'Failed to load comments.';
          renderComments();
          return;

        case CommentEvent.updated:
          state.comments = payload.comments || [];
          if (state.editingId && !state.comments.some((item) => item.id === state.editingId)) {
            state.editingId = null;
            state.editingDraft = '';
          }
          renderComments();
          return;

        case CommentEvent.edit_started: {
          const target = state.comments.find((item) => item.id === payload.id);
          if (!target) {
            return;
          }
          state.editingId = target.id;
          state.editingDraft = target.text;
          renderComments();
          const editInput = listEl.querySelector('.comment-edit-input');
          if (editInput) {
            editInput.focus();
            editInput.setSelectionRange(editInput.value.length, editInput.value.length);
          }
          return;
        }

        case CommentEvent.edit_cancelled:
          state.editingId = null;
          state.editingDraft = '';
          renderComments();
          return;

        case CommentEvent.busy_changed:
          state.busy = Boolean(payload.busy);
          renderComments();
          return;
      }
    }

    async function mutateComments(payload) {
      assertEnum(CommentAction, payload.action);
      transition(CommentEvent.busy_changed, { busy: true });
      try {
        const response = await fetch(commentsApiPath, {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify(payload),
        });
        const data = await response.json();
        if (!response.ok) {
          throw new Error(data.error || `HTTP ${response.status}`);
        }
        if (payload.action === CommentAction.update) {
          state.editingId = null;
          state.editingDraft = '';
        }
        transition(CommentEvent.updated, { comments: data.comments });
        return data.comments;
      } catch (error) {
        console.error(error);
        window.alert(error.message);
        return null;
      } finally {
        transition(CommentEvent.busy_changed, { busy: false });
      }
    }

    async function loadComments() {
      try {
        const response = await fetch(commentsApiPath);
        const data = await response.json();
        if (!response.ok) {
          throw new Error(data.error || `HTTP ${response.status}`);
        }
        transition(CommentEvent.loaded, { comments: data.comments });
      } catch (error) {
        console.error(error);
        transition(CommentEvent.load_failed, { message: error.message });
      }
    }

    newCommentTextEl.addEventListener('input', syncComposeButton);

    newCommentTextEl.addEventListener('keydown', (event) => {
      if ((event.ctrlKey || event.metaKey) && event.key === 'Enter' && !addCommentBtnEl.disabled) {
        event.preventDefault();
        composeFormEl.requestSubmit();
      }
    });

    composeFormEl.addEventListener('submit', async (event) => {
      event.preventDefault();
      const text = newCommentTextEl.value;
      if (!text.trim() || state.busy) {
        return;
      }
      const updated = await mutateComments({ action: CommentAction.add, text });
      if (updated) {
        newCommentTextEl.value = '';
        syncComposeButton();
      }
    });

    listEl.addEventListener('input', (event) => {
      const input = event.target.closest('.comment-edit-input');
      if (!input) {
        return;
      }
      state.editingDraft = input.value;
      const saveButton = input
        .closest('.comment-item')
        ?.querySelector('[data-comment-action="save-edit"]');
      if (saveButton) {
        saveButton.disabled = state.busy || !state.editingDraft.trim();
      }
    });

    listEl.addEventListener('keydown', (event) => {
      const input = event.target.closest('.comment-edit-input');
      if (!input) {
        return;
      }
      if (event.key === 'Escape' && !state.busy) {
        event.preventDefault();
        event.stopPropagation();
        transition(CommentEvent.edit_cancelled);
        return;
      }
      if ((event.ctrlKey || event.metaKey) && event.key === 'Enter' && !state.busy) {
        const text = state.editingDraft;
        if (!text.trim() || !state.editingId) {
          return;
        }
        event.preventDefault();
        mutateComments({ action: CommentAction.update, id: state.editingId, text });
      }
    });

    listEl.addEventListener('click', (event) => {
      const button = event.target.closest('[data-comment-action]');
      if (!button || state.busy) {
        return;
      }
      const action = button.dataset.commentAction;
      const id = button.dataset.id;
      if (action === 'start-edit' && id) {
        transition(CommentEvent.edit_started, { id });
      } else if (action === 'cancel-edit') {
        transition(CommentEvent.edit_cancelled);
      } else if (action === 'save-edit' && id) {
        if (!state.editingDraft.trim()) {
          return;
        }
        mutateComments({ action: CommentAction.update, id, text: state.editingDraft });
      } else if (action === 'delete' && id) {
        mutateComments({ action: CommentAction.remove_id, id });
      }
    });

    loadComments();
  })();
</script>)TXTHTML";

} // namespace txthighlight::assets

#endif // COMMENTS_SECTION_HPP
