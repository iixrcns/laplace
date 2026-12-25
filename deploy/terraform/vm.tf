# The whole docker compose stack on one Ubuntu VM.
# Azure for Students gives zero vCPU quota for the VM families AKS accepts and refuses to raise
# it, so this is what actually runs there. Turn on with vm_enabled = true.

locals {
  vm_location = coalesce(var.vm_location, azurerm_resource_group.main.location)
}

resource "azurerm_virtual_network" "vm" {
  count               = var.vm_enabled ? 1 : 0
  name                = "vnet-${var.name_prefix}-${local.suffix}"
  location            = local.vm_location
  resource_group_name = azurerm_resource_group.main.name
  address_space       = ["10.40.0.0/16"]
  tags                = var.tags
}

resource "azurerm_subnet" "vm" {
  count                = var.vm_enabled ? 1 : 0
  name                 = "snet-vm"
  resource_group_name  = azurerm_resource_group.main.name
  virtual_network_name = azurerm_virtual_network.vm[0].name
  address_prefixes     = ["10.40.1.0/24"]
}

resource "azurerm_public_ip" "vm" {
  count               = var.vm_enabled ? 1 : 0
  name                = "pip-${var.name_prefix}-${local.suffix}"
  location            = local.vm_location
  resource_group_name = azurerm_resource_group.main.name
  allocation_method   = "Static"
  sku                 = "Standard"
  domain_name_label   = "${var.name_prefix}-${local.suffix}"
  tags                = var.tags
}

resource "azurerm_network_security_group" "vm" {
  count               = var.vm_enabled ? 1 : 0
  name                = "nsg-${var.name_prefix}-${local.suffix}"
  location            = local.vm_location
  resource_group_name = azurerm_resource_group.main.name
  tags                = var.tags

  security_rule {
    name                       = "ssh"
    priority                   = 100
    direction                  = "Inbound"
    access                     = "Allow"
    protocol                   = "Tcp"
    source_port_range          = "*"
    destination_port_range     = "22"
    source_address_prefixes    = var.vm_ssh_allowed_cidrs
    destination_address_prefix = "*"
  }

  # Console (18080), engine PostgreSQL protocol (15433), Grafana (13001). The control plane API is
  # reached through the console's /api proxy; gRPC, Prometheus and PostgreSQL stay closed.
  security_rule {
    name                       = "app"
    priority                   = 110
    direction                  = "Inbound"
    access                     = "Allow"
    protocol                   = "Tcp"
    source_port_range          = "*"
    destination_port_ranges    = ["18080", "15433", "13001"]
    source_address_prefixes    = var.vm_app_allowed_cidrs
    destination_address_prefix = "*"
  }
}

resource "azurerm_network_interface" "vm" {
  count               = var.vm_enabled ? 1 : 0
  name                = "nic-${var.name_prefix}-${local.suffix}"
  location            = local.vm_location
  resource_group_name = azurerm_resource_group.main.name
  tags                = var.tags

  ip_configuration {
    name                          = "primary"
    subnet_id                     = azurerm_subnet.vm[0].id
    private_ip_address_allocation = "Dynamic"
    public_ip_address_id          = azurerm_public_ip.vm[0].id
  }
}

resource "azurerm_network_interface_security_group_association" "vm" {
  count                     = var.vm_enabled ? 1 : 0
  network_interface_id      = azurerm_network_interface.vm[0].id
  network_security_group_id = azurerm_network_security_group.vm[0].id
}

resource "azurerm_linux_virtual_machine" "vm" {
  count                 = var.vm_enabled ? 1 : 0
  name                  = "vm-${var.name_prefix}-${local.suffix}"
  location              = local.vm_location
  resource_group_name   = azurerm_resource_group.main.name
  size                  = var.vm_size
  admin_username        = var.vm_admin_user
  network_interface_ids = [azurerm_network_interface.vm[0].id]
  tags                  = var.tags

  admin_ssh_key {
    username   = var.vm_admin_user
    public_key = file(pathexpand(var.vm_ssh_public_key_path))
  }

  os_disk {
    caching              = "ReadWrite"
    storage_account_type = "StandardSSD_LRS"
    disk_size_gb         = var.vm_os_disk_gb
  }

  source_image_reference {
    publisher = "Canonical"
    offer     = "ubuntu-24_04-lts"
    sku       = "server"
    version   = "latest"
  }

  # Docker Engine + compose plugin from Ubuntu's archive; the stack itself is copied over SSH.
  custom_data = base64encode(<<-EOT
    #cloud-config
    package_update: true
    packages: [docker.io, docker-compose-v2]
    runcmd:
      - systemctl enable --now docker
      - usermod -aG docker ${var.vm_admin_user}
    EOT
  )
}
