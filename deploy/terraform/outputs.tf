output "resource_group" { value = azurerm_resource_group.main.name }
output "acr_login_server" { value = azurerm_container_registry.main.login_server }
output "aks_name" { value = var.aks_enabled ? azurerm_kubernetes_cluster.main[0].name : null }
output "postgres_fqdn" { value = var.managed_postgres ? azurerm_postgresql_flexible_server.main[0].fqdn : "postgres.laplacedb.svc (in-cluster)" }
output "storage_account" { value = azurerm_storage_account.main.name }
output "uploads_container" { value = azurerm_storage_container.uploads.name }
output "key_vault_uri" { value = azurerm_key_vault.main.vault_uri }
output "log_analytics_workspace_id" { value = azurerm_log_analytics_workspace.main.id }
output "get_credentials" {
  value = var.aks_enabled ? "az aks get-credentials -g ${azurerm_resource_group.main.name} -n ${azurerm_kubernetes_cluster.main[0].name}" : null
}
output "vm_public_ip" { value = var.vm_enabled ? azurerm_public_ip.vm[0].ip_address : null }
output "vm_fqdn" { value = var.vm_enabled ? azurerm_public_ip.vm[0].fqdn : null }
output "vm_ssh" { value = var.vm_enabled ? "ssh ${var.vm_admin_user}@${azurerm_public_ip.vm[0].ip_address}" : null }
