variable "subscription_id" {
  type        = string
  description = "Azure subscription id."
}

variable "name_prefix" {
  type        = string
  default     = "laplacedb"
  description = "Prefix for resource names (lowercase letters/digits, <= 12 chars)."
}

variable "location" {
  type    = string
  default = "westeurope"
}

variable "aks_node_count" {
  type    = number
  default = 3
}

variable "aks_vm_size" {
  type    = string
  default = "Standard_D4s_v5"
}

variable "postgres_sku" {
  type    = string
  default = "B_Standard_B2s"
}

variable "postgres_storage_mb" {
  type    = number
  default = 32768
}

variable "postgres_admin_login" {
  type    = string
  default = "ldbadmin"
}

variable "tags" {
  type    = map(string)
  default = { project = "laplacedb" }
}

variable "managed_postgres" {
  description = "Azure Database for PostgreSQL Flexible Server; false = run PostgreSQL in the cluster (deploy/k8s/postgres.yaml)"
  type        = bool
  default     = true
}

variable "aks_os_disk_gb" {
  type    = number
  default = 128
}

variable "aks_enabled" {
  description = "Create the AKS cluster (deploy/k8s). false where the subscription has no quota for AKS VM sizes."
  type        = bool
  default     = true
}

variable "vm_enabled" {
  description = "Single Ubuntu VM running deploy/docker-compose.yml (vm.tf)"
  type        = bool
  default     = false
}

variable "vm_size" {
  type    = string
  default = "Standard_B4as_v2"
}

variable "vm_os_disk_gb" {
  type    = number
  default = 64
}

variable "vm_admin_user" {
  type    = string
  default = "ldb"
}

variable "vm_ssh_public_key_path" {
  type    = string
  default = "~/.ssh/id_ed25519.pub"
}

variable "vm_ssh_allowed_cidrs" {
  description = "Source addresses allowed to SSH into the VM"
  type        = list(string)
  default     = []
}

variable "vm_app_allowed_cidrs" {
  description = "Source addresses allowed to reach the console, engine PG port and Grafana"
  type        = list(string)
  default     = ["0.0.0.0/0"]
}

variable "vm_location" {
  description = "Region for the VM and its network; null = the resource group's region"
  type        = string
  default     = null
}
