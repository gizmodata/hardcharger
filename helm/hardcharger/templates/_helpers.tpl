{{/* Values files may supply float64. Integer options reject exponential notation. */}}
{{- define "hardcharger.envValue" -}}
{{- if and (kindIs "float64" .) (eq . (floor .)) -}}
{{- printf "%.0f" . | quote -}}
{{- else -}}
{{- . | quote -}}
{{- end -}}
{{- end -}}

{{- define "hardcharger.name" -}}
{{- .Chart.Name -}}
{{- end -}}

{{- define "hardcharger.fullname" -}}
{{- printf "%s-%s" .Release.Name .Chart.Name | trunc 63 | trimSuffix "-" -}}
{{- end -}}

{{- define "hardcharger.headless" -}}
{{- printf "%s-nodes" (include "hardcharger.fullname" .) -}}
{{- end -}}

{{- define "hardcharger.labels" -}}
app.kubernetes.io/name: {{ include "hardcharger.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
app.kubernetes.io/version: {{ .Values.image.tag | default .Chart.AppVersion | quote }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
{{- end -}}

{{- define "hardcharger.selectorLabels" -}}
app.kubernetes.io/name: {{ include "hardcharger.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
{{- end -}}

{{/* The cluster id: as given, else derived from the release (stable across upgrades). */}}
{{- define "hardcharger.clusterId" -}}
{{- if .Values.cluster.id -}}
{{- .Values.cluster.id -}}
{{- else -}}
{{- $h := printf "%s/%s" .Release.Namespace .Release.Name | sha256sum -}}
{{- printf "%s-%s-4%s-8%s-%s" (substr 0 8 $h) (substr 8 12 $h) (substr 13 16 $h) (substr 17 20 $h) (substr 20 32 $h) -}}
{{- end -}}
{{- end -}}

{{/* A pod's name and its stable DNS name under the headless Service. */}}
{{- define "hardcharger.podName" -}}
{{- printf "%s-%d" (include "hardcharger.fullname" .root) .index -}}
{{- end -}}
{{- define "hardcharger.podDns" -}}
{{- printf "%s.%s.%s.svc" (include "hardcharger.podName" .) (include "hardcharger.headless" .root) .root.Release.Namespace -}}
{{- end -}}

{{/* The peer list every node gets: every pod's cluster URL (a node skips its own at startup). */}}
{{- define "hardcharger.peers" -}}
{{- $root := . -}}
{{- $peers := list -}}
{{- range $i := until (int .Values.cluster.nodes) -}}
{{- $peers = append $peers (printf "https://%s:%d" (include "hardcharger.podDns" (dict "root" $root "index" $i)) (int $root.Values.cluster.port)) -}}
{{- end -}}
{{- join "," $peers -}}
{{- end -}}

{{/* Only rendered into the quickstart Secret. The server mounts just this entry. */}}
{{- define "hardcharger.quickstartSql" -}}
LOAD postgres;
LOAD ducklake;
INSTALL httpfs;
LOAD httpfs;
CREATE OR REPLACE SECRET lake_objects (
  TYPE s3, ENDPOINT '{{ .s3 }}', REGION 'us-east-1', USE_SSL false, URL_STYLE 'path',
  KEY_ID '{{ .user }}', SECRET '{{ .password }}', SCOPE 's3://lake/'
);
CREATE OR REPLACE SECRET lake_catalog (
  TYPE postgres, HOST '{{ .pg }}', PORT 5432, DATABASE 'lake', USER 'lake', PASSWORD '{{ .catalog }}'
);
CREATE OR REPLACE SECRET shared_lake (
  TYPE ducklake, METADATA_PATH '', DATA_PATH 's3://lake/', METADATA_SCHEMA 'public',
  METADATA_PARAMETERS MAP {'TYPE': 'postgres', 'SECRET': 'lake_catalog'}
);
ATTACH 'ducklake:shared_lake' AS lake;
USE lake;
{{ .extra }}
{{- end -}}
