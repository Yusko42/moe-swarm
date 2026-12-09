<script setup lang="ts">
defineProps<{ percent: number }>();
</script>

<template>
  <div class="usage">
    <span id="usage-caption">Диалог занят на {{ percent }} %</span>
    <progress
      :value="percent"
      max="100"
      aria-labelledby="usage-caption"
    ></progress>
  </div>
</template>
