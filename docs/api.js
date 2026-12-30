function generateExamples(endpoint, method, body = null) {
  const path = endpoint.trim();
  const url = 'https://localhost:47990' + path;
  const verb = method.trim();
  const json = JSON.stringify(body);
  const shellQuote = String.raw`'\''`;
  const curlBody = body ? ` --json '${json.replaceAll("'", shellQuote)}'` : '';
  const pythonBody = body ? `, json=json.loads(${JSON.stringify(json)})` : '';
  const jsBody = body ? `,
  headers: { 'Content-Type': 'application/json' },
  body: JSON.stringify(${json})` : '';
  const psBody = body ? ` \`
  -ContentType 'application/json' -Body '${json.replaceAll("'", "''")}'` : '';

  return {
    cURL: `curl --cookie "$cookies" -X ${verb} '${url}'${curlBody}`,
    Python: `${body ? 'import json\n' : ''}response = session.${verb.toLowerCase()}('${url}'${pythonBody})
response.raise_for_status()`,
    JavaScript: `fetch('.${path}', {
  method: '${verb}'${jsBody}
}).then(response => console.log(response.status));`,
    PowerShell: `Invoke-RestMethod \`
  -WebSession $sunshineSession \`
  -Uri '${url}' \`
  -Method ${verb}${psBody}`
  };
}

function escapeHtml(value) {
  return value
    .replaceAll('&', '&amp;')
    .replaceAll('<', '&lt;')
    .replaceAll('>', '&gt;')
    .replaceAll('"', '&quot;')
    .replaceAll("'", '&#039;');
}

function createTabs(examples) {
  const languages = {
    cURL: 'bash',
    Python: 'python',
    JavaScript: 'javascript',
    PowerShell: 'powershell'
  };
  const tabs = Object.entries(examples).map(([label, example]) => `
    <li>
      <strong class="dockle-tab-title">${escapeHtml(label)}</strong>
      <pre data-dockle-language="${languages[label]}"><code>${escapeHtml(example)}</code></pre>
    </li>`).join('');

  return `<div class="dockle-tabs dockle-tabs-alias" data-dockle-tab-group="api-language"><ul>${tabs}</ul></div>`;
}
