<script setup lang="ts">
import { computed, nextTick, onUnmounted, ref, watch } from 'vue';
import ChatComposer from './components/ChatComposer.vue';
import ChatDialogue from './components/ChatDialogue.vue';
import ChatNotice from './components/ChatNotice.vue';
import ChatUsage from './components/ChatUsage.vue';
import { connectChat } from './live';
import {
  busyStates,
  errorLabels,
  fixture,
  isState,
  parseErrorCode,
  stateNames,
  streamSample,
  type ErrorCode,
  type StateId,
} from './states';

const params = new URLSearchParams(location.search);
const live = params.get('mode') === 'live';
const requestedState = params.get('state');
const scenario = ref<StateId>(
  !live && isState(requestedState) ? requestedState : 'empty',
);
const errorCode = ref(parseErrorCode(params.get('error')));
const view = ref(fixture(scenario.value, errorCode.value));
const busy = computed(() => busyStates.includes(view.value.state));
const actions = live
  ? connectChat(
      () => view.value,
      (next) => {
        view.value = next;
      },
    )
  : undefined;

function selectState(state: StateId, code: ErrorCode = errorCode.value) {
  const url = new URL(location.href);
  url.searchParams.set('state', state);
  if (state === 'error') url.searchParams.set('error', code);
  else url.searchParams.delete('error');
  history.replaceState(null, '', url);
  scenario.value = state;
  errorCode.value = code;
  view.value = fixture(state, code);
}

function changeState(event: Event) {
  const value = (event.target as HTMLSelectElement).value;
  if (isState(value)) selectState(value);
}

function changeError(event: Event) {
  selectState(
    'error',
    parseErrorCode((event.target as HTMLSelectElement).value),
  );
}

function reset() {
  if (live) view.value = fixture('empty');
  else selectState('empty');
}

async function suggest(prompt: string) {
  view.value.draft = prompt;
  if (!live && scenario.value === 'empty') {
    selectState('ready');
    view.value.draft = prompt;
  }
  await nextTick();
  document.getElementById('prompt')?.focus();
}

watch(
  view,
  (current, _, onCleanup) => {
    if (live || current.state !== 'streaming') return;
    const message = current.messages.at(-1);
    if (!message) return;
    if (window.matchMedia?.('(prefers-reduced-motion: reduce)').matches) {
      message.text += streamSample.join('');
      return;
    }
    let index = 0;
    const timer = window.setInterval(() => {
      message.text += streamSample[index++];
      if (index >= streamSample.length) window.clearInterval(timer);
    }, 125);
    onCleanup(() => window.clearInterval(timer));
  },
  { immediate: true },
);

onUnmounted(() => actions?.stop());
</script>

<template>
  <div class="shell">
    <aside class="sidebar" aria-label="Панель чата">
      <div class="brand">
        <img src="/favicon.svg" alt="" />
        <span>swarm</span>
      </div>
      <div class="sidebar-controls">
        <div class="sidebar-heading" :class="{ 'sidebar-heading--live': live }">
          <span class="mode-dot" aria-hidden="true"></span
          >{{ live ? 'Потоковый чат' : 'Макет ФТ‑7' }}
        </div>
        <template v-if="!live">
          <div class="scenario-control">
            <label for="state">Состояние страницы</label>
            <select id="state" :value="scenario" @change="changeState">
              <option
                v-for="(label, value) in stateNames"
                :key="value"
                :value="value"
              >
                {{ label }}
              </option>
            </select>
          </div>
          <div v-if="scenario === 'error'" class="scenario-control">
            <label for="error-code">Пункт ошибки ФТ-7</label>
            <select id="error-code" :value="errorCode" @change="changeError">
              <option
                v-for="(label, value) in errorLabels"
                :key="value"
                :value="value"
              >
                {{ value }} · {{ label }}
              </option>
            </select>
          </div>
        </template>
      </div>
      <a class="mode-link" :href="live ? '?state=empty' : '?mode=live'">
        {{ live ? 'Все состояния' : 'Проверить SSE' }}
        <span class="link-arrow" aria-hidden="true"></span>
      </a>
    </aside>

    <main class="main">
      <section class="chat" aria-labelledby="chat-title">
        <header class="chat-header">
          <h1 id="chat-title">Чат с роем</h1>
          <button
            id="new-chat"
            class="secondary-button"
            type="button"
            :disabled="busy"
            @click="reset"
          >
            <span class="plus-icon" aria-hidden="true"></span>Новый диалог
          </button>
        </header>
        <ChatDialogue
          :messages="view.messages"
          :scenario="scenario"
          @suggest="suggest"
        />
        <div class="chat-bottom">
          <ChatUsage :percent="view.usage" />
          <ChatNotice :text="view.notice" :tone="view.tone" />
          <ChatComposer
            v-model="view.draft"
            :busy="busy"
            :queued="view.state === 'queued'"
            :live="live"
            @submit="actions?.submit()"
            @stop="actions?.stop()"
          />
        </div>
      </section>
    </main>
  </div>
</template>
