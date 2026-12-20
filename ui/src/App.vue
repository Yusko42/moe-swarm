<script setup lang="ts">
import { computed, ref, watch } from 'vue';
import type { ChatScreen } from './chat';
import ChatButton from './components/ChatButton.vue';
import ChatComposer from './components/ChatComposer.vue';
import ChatConversation from './components/ChatConversation.vue';
import { isScenarioId, scenarios, type ScenarioId } from './demo/scenarios';
import { useStreamingChat } from './api/useStreamingChat';
const params = new URLSearchParams(location.search);
const state = params.get('state');
const selected = ref<ScenarioId | 'stream'>(isScenarioId(state) ? state : 'stream');
const live = useStreamingChat(() => selected.value === 'stream');
const usernameKey = 'moe-swarm.display-name';
const username = ref(readUsername());
const displayName = computed(() => username.value.trim() || 'Пользователь');
const animatedLength = ref(0);
const screen = computed<ChatScreen>(() => {
  if (selected.value === 'stream') return live.screen;
  const snapshot = scenarios[selected.value].screen;
  return {
    ...snapshot,
    messages: snapshot.messages.map((message) =>
      message.generating
        ? { ...message, text: message.text.slice(0, animatedLength.value) }
        : message,
    ),
  };
});

function readUsername() {
  try {
    return localStorage.getItem(usernameKey) ?? '';
  } catch {
    return '';
  }
}

function saveUsername() {
  username.value = username.value.trim();
  try {
    localStorage.setItem(usernameKey, username.value);
  } catch {
    // The name remains available for the current page.
  }
}

watch(
  selected,
  (value, _previous, onCleanup) => {
    if (value === 'stream') return;
    if (value !== 'generating' && value !== 'retrying') return;
    const message = scenarios[value].screen.messages.at(-1);
    if (!message) return;

    const fullLength = message.text.length;
    const reducedMotion = matchMedia('(prefers-reduced-motion: reduce)').matches;
    animatedLength.value = reducedMotion ? fullLength : 0;
    if (reducedMotion) return;

    const timer = window.setInterval(() => {
      animatedLength.value = Math.min(fullLength, animatedLength.value + 5);
      if (animatedLength.value >= fullLength) window.clearInterval(timer);
    }, 65);
    onCleanup(() => window.clearInterval(timer));
  },
  { immediate: true },
);

function selectView(event: Event) {
  const value = (event.target as HTMLSelectElement).value;
  selected.value = isScenarioId(value) ? value : 'stream';
  const url = new URL(location.href);
  url.searchParams.delete('mode');
  url.searchParams.delete('state');
  if (selected.value !== 'stream') url.searchParams.set('state', selected.value);
  history.replaceState(null, '', url);
}

function performAction() {
  if (selected.value !== 'stream') return;
  if (screen.value.action === 'send') void live.send();
  else void live.interrupt();
}

function startNewDialog() {
  if (selected.value === 'stream') live.reset();
}
</script>

<template>
  <div class="app">
    <header class="topbar">
      <div class="topbar__inner">
        <div class="brand">
          <span class="brand__mark" aria-hidden="true"><i></i><i></i><i></i></span>
          <span>MoE Swarm</span>
        </div>
        <div class="topbar__controls">
          <div class="topbar__field">
            <label for="chat-username">Имя пользователя</label>
            <input
              id="chat-username"
              v-model="username"
              type="text"
              maxlength="40"
              autocomplete="nickname"
              placeholder="Пользователь"
              @change="saveUsername"
            />
          </div>
          <div class="topbar__field">
            <label for="chat-state">Сценарий</label>
            <select
              id="chat-state"
              :value="selected"
              :disabled="live.screen.action !== 'send'"
              @change="selectView"
            >
              <option value="stream">Чат с сервером</option>
              <option v-for="(scenario, id) in scenarios" :key="id" :value="id">
                {{ scenario.label }}
              </option>
            </select>
          </div>
        </div>
      </div>
    </header>

    <main class="workspace" aria-labelledby="chat-title">
      <div class="workspace__header">
        <h1 id="chat-title">Чат с роем</h1>
        <ChatButton kind="secondary" :disabled="screen.action !== 'send'" @click="startNewDialog">
          <span class="new-icon" aria-hidden="true">+</span>
          Новый диалог
        </ChatButton>
      </div>
      <div class="chat-panel">
        <ChatConversation :messages="screen.messages" :view="selected" :username="displayName" />
        <div class="usage" :data-full="screen.usage === 100">
          <label for="context-usage">Диалог занят на {{ screen.usage }} %</label>
          <span v-if="screen.contextNote">({{ screen.contextNote }})</span>
          <span v-if="screen.queue">
            Активных запросов: {{ screen.queue.active }} · В очереди: {{ screen.queue.waiting }}
          </span>
          <progress id="context-usage" :value="screen.usage" max="100"></progress>
        </div>
        <ChatComposer
          :draft="screen.draft"
          :action="screen.action"
          :action-pending="screen.actionPending"
          :notice="screen.notice"
          :preview="selected !== 'stream'"
          @draft="live.setDraft"
          @action="performAction"
        />
      </div>
    </main>
  </div>
</template>
